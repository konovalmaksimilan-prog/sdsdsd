#include "bhop.h"

#include <Windows.h>
#include <timeapi.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

#include "../../../patterns.h"
#include "../../chadware2.h"
#include "../../config/config.h"
#include "../../globals/globals.h"
#include "../../utils/memory/patternscan/patternscan.h"
#include "../../utils/schema/schema.h"
#include "../../../cs2/entity/C_CSPlayerPawn/C_CSPlayerPawn.h"

#pragma comment(lib, "winmm.lib")

namespace
{
    constexpr std::uint32_t JUMP_PRESS = 65537;
    constexpr std::uint32_t JUMP_RELEASE = 256;
    constexpr std::uint32_t FL_ONGROUND = 1u << 0;
    constexpr std::ptrdiff_t BUTTON_STATE = 0x30;

    struct Player
    {
        std::uint8_t* pawn = nullptr;
        bool alive = false;
        std::uint32_t flags = 0;
        float yaw = 0.0f;
        bool yawOk = false;
    };

    std::atomic_bool g_running{ false };
    std::atomic_bool g_shutdownRequested{ false };
    std::thread g_thread;

    std::uint32_t* g_jumpState = nullptr;
    unsigned long long g_nextJumpLookup = 0;
    bool g_holding = false;

    std::uint32_t* g_leftState = nullptr;
    std::uint32_t* g_rightState = nullptr;
    unsigned long long g_nextStrafeLookup = 0;
    bool g_strafing = false;
    float g_lastYaw = 0.0f;
    bool g_haveYaw = false;
    int g_strafeDirection = 0;
    double g_lastTurnAt = 0.0;

    bool SafeCopy(void* destination, const void* source, std::size_t size)
    {
        __try
        {
            std::memcpy(destination, source, size);
            return true;
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            return false;
        }
    }

    double NowMs()
    {
        static LARGE_INTEGER frequency{};
        LARGE_INTEGER now{};
        if (!frequency.QuadPart)
            QueryPerformanceFrequency(&frequency);
        QueryPerformanceCounter(&now);
        return static_cast<double>(now.QuadPart) * 1000.0 / static_cast<double>(frequency.QuadPart);
    }

    bool GameFocused()
    {
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        return pid == GetCurrentProcessId();
    }

    using SdlGetKeyboardFocusFn = void* (*)();
    using SdlTextInputActiveFn = bool (*)(void*);
    std::atomic<SdlGetKeyboardFocusFn> g_sdlKeyboardFocus{ nullptr };
    std::atomic<SdlTextInputActiveFn> g_sdlTextInputActive{ nullptr };
    std::atomic_bool g_sdlResolved{ false };

    bool TypingInGame()
    {
        if (!g_sdlResolved.load(std::memory_order_acquire))
        {
            if (const HMODULE sdl = GetModuleHandleW(L"SDL3.dll"))
            {
                g_sdlKeyboardFocus.store(reinterpret_cast<SdlGetKeyboardFocusFn>(GetProcAddress(sdl, "SDL_GetKeyboardFocus")));
                g_sdlTextInputActive.store(reinterpret_cast<SdlTextInputActiveFn>(GetProcAddress(sdl, "SDL_TextInputActive")));
            }
            g_sdlResolved.store(true, std::memory_order_release);
        }

        const SdlGetKeyboardFocusFn focus = g_sdlKeyboardFocus.load();
        const SdlTextInputActiveFn active = g_sdlTextInputActive.load();
        if (!focus || !active)
            return false;

        void* window = focus();
        return window && active(window);
    }

    // Поиск глобальной кнопки (jump / left / right) по паттерну регистрации кнопок
    std::uint32_t* FindButtonState(const char* wanted)
    {
        std::uint8_t* match = M::scan("client.dll", Patterns::ButtonRegistration);
        if (!match)
            return nullptr;

        const auto target = [](std::uint8_t* instruction) {
            return instruction + 7 + *reinterpret_cast<std::int32_t*>(instruction + 3);
            };

        std::uint8_t* nameField = target(match + 10);
        std::uint8_t* head = target(match + 22);
        std::uint8_t* nextField = target(match + 36);
        std::uint8_t* button = target(match + 43);

        const std::ptrdiff_t nameOffset = nameField - button;
        const std::ptrdiff_t nextOffset = nextField - button;
        if (nameOffset < 0 || nameOffset > 0x100 || nextOffset <= BUTTON_STATE || nextOffset > 0x400)
            return nullptr;

        std::uint8_t* node = nullptr;
        if (!SafeCopy(&node, head, sizeof(node)))
            return nullptr;

        for (int i = 0; node && i < 512; ++i)
        {
            const char* name = nullptr;
            char text[32]{};

            if (SafeCopy(&name, node + nameOffset, sizeof(name)) && name &&
                SafeCopy(text, name, sizeof(text) - 1) && std::strcmp(text, wanted) == 0)
                return reinterpret_cast<std::uint32_t*>(node + BUTTON_STATE);

            if (!SafeCopy(&node, node + nextOffset, sizeof(node)))
                break;
        }
        return nullptr;
    }

    std::uint32_t* JumpState()
    {
        if (!g_jumpState && GetTickCount64() >= g_nextJumpLookup)
        {
            g_jumpState = FindButtonState("jump");
            g_nextJumpLookup = GetTickCount64() + 5000;
        }
        return g_jumpState;
    }

    void ReleaseJump()
    {
        if (!g_holding)
            return;

        if (g_jumpState)
            *g_jumpState = JUMP_RELEASE;
        g_holding = false;
    }

    bool KeyHeld(int vk)
    {
        return (GetAsyncKeyState(vk) & 0x8000) != 0;
    }

    void ReleaseStrafe()
    {
        if (!g_strafing)
            return;

        if (g_leftState)
            *g_leftState = KeyHeld('A') ? JUMP_PRESS : JUMP_RELEASE;
        if (g_rightState)
            *g_rightState = KeyHeld('D') ? JUMP_PRESS : JUMP_RELEASE;

        g_strafing = false;
        g_strafeDirection = 0;
    }

    void RunAutoStrafe(const Player& p, double now)
    {
        if (!g_leftState && GetTickCount64() >= g_nextStrafeLookup)
        {
            g_leftState = FindButtonState("left");
            g_rightState = FindButtonState("right");
            if (!g_leftState || !g_rightState)
                g_leftState = g_rightState = nullptr;
            g_nextStrafeLookup = GetTickCount64() + 5000;
        }

        if (!g_leftState || !p.yawOk)
            return;

        if (KeyHeld('A') || KeyHeld('D'))
        {
            ReleaseStrafe();
            g_haveYaw = false;
            return;
        }

        if (g_haveYaw)
        {
            float delta = p.yaw - g_lastYaw;
            while (delta > 180.0f)
                delta -= 360.0f;
            while (delta < -180.0f)
                delta += 360.0f;

            if (std::fabs(delta) > 0.05f)
            {
                g_strafeDirection = delta > 0.0f ? 1 : -1;
                g_lastTurnAt = now;
            }
        }

        g_lastYaw = p.yaw;
        g_haveYaw = true;

        if (now - g_lastTurnAt > 40.0)
            g_strafeDirection = 0;

        *g_leftState = g_strafeDirection > 0 ? JUMP_PRESS : JUMP_RELEASE;
        *g_rightState = g_strafeDirection < 0 ? JUMP_PRESS : JUMP_RELEASE;
        g_strafing = true;
    }

    Player ReadPlayerThread()
    {
        Player p;

        std::uint8_t* pawn = nullptr;
        __try
        {
            if (g_ctx)
                pawn = reinterpret_cast<std::uint8_t*>(g_ctx->local_pawn);
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            pawn = nullptr;
        }

        if (!pawn)
            return p;

        const std::uint32_t healthOffset = SchemaFinder::GetCached<hash_32_fnv1a_const("C_BaseEntity->m_iHealth")>();
        const std::uint32_t flagsOffset = SchemaFinder::GetCached<hash_32_fnv1a_const("C_BaseEntity->m_fFlags")>();

        std::int32_t health = 0;
        if (!healthOffset || !flagsOffset ||
            !SafeCopy(&health, pawn + healthOffset, sizeof(health)) ||
            !SafeCopy(&p.flags, pawn + flagsOffset, sizeof(p.flags)))
            return Player{};

        p.pawn = pawn;
        p.alive = health > 0;

        if (const std::uint32_t anglesOffset = SchemaFinder::GetCached<hash_32_fnv1a_const("C_CSPlayerPawn->m_angEyeAngles")>())
            p.yawOk = SafeCopy(&p.yaw, pawn + anglesOffset + sizeof(float), sizeof(p.yaw)) && std::isfinite(p.yaw);

        return p;
    }

    void RunBhop(const Player& p)
    {
        const bool wanted = Bhop::bhopEnabled.load(std::memory_order_relaxed) &&
            p.alive && GameFocused() && !TypingInGame() &&
            (GetAsyncKeyState(VK_SPACE) & 0x8000) != 0;

        std::uint32_t* state = JumpState();

        if (!wanted || !state)
        {
            ReleaseJump();
            ReleaseStrafe();
            g_haveYaw = false;
            return;
        }

        g_holding = true;

        if (p.flags & FL_ONGROUND)
        {
            *state = JUMP_PRESS;
            ReleaseStrafe();
            g_haveYaw = false;
            return;
        }

        *state = JUMP_RELEASE;

        if (Bhop::autoStrafeEnabled.load(std::memory_order_relaxed))
            RunAutoStrafe(p, NowMs());
        else
            ReleaseStrafe();
    }

    void ThreadMain()
    {
        timeBeginPeriod(1);

        while (!g_shutdownRequested.load(std::memory_order_acquire))
        {
            const Player player = ReadPlayerThread();
            RunBhop(player);
            Sleep(1);
        }

        ReleaseJump();
        ReleaseStrafe();
        timeEndPeriod(1);
    }
}

void Bhop::Initialize()
{
    if (g_running.exchange(true, std::memory_order_acq_rel))
        return;

    g_shutdownRequested.store(false, std::memory_order_release);
    g_thread = std::thread(ThreadMain);
}

void Bhop::Shutdown()
{
    g_shutdownRequested.store(true, std::memory_order_release);

    if (g_thread.joinable())
        g_thread.join();

    g_running.store(false, std::memory_order_release);
}