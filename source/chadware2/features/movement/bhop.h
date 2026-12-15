#pragma once
#include <atomic>

namespace Bhop {
    // Тумблеры для ImGui / конфига
    inline std::atomic<bool> bhopEnabled{ false };
    inline std::atomic<bool> autoStrafeEnabled{ false };

    void Initialize();
    void Shutdown();
}