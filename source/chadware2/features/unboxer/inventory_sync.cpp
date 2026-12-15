#include "inventory_sync.h"
#include "game_inventory.h"
#include "../../config/config.h"

#include <algorithm>
#include <array>
#include <functional>
#include <unordered_map>

namespace
{
    struct CreatedEntry
    {
        std::uint64_t id = 0;
        std::string slot;
        std::uint64_t hash = 0;
        bool external = false; // true = предмет реальный/стоковый, не наш; не удалять через RemoveItem
    };

    std::unordered_map<std::uint64_t, CreatedEntry> g_created;
    std::uint32_t g_counter = 1;
    thread_local bool g_syncing = false;

    struct SyncGuard
    {
        SyncGuard() { g_syncing = true; }
        ~SyncGuard() { g_syncing = false; }
    };

    std::uint64_t MakeKey(int team, int kind, std::uint16_t def)
    {
        return (std::uint64_t(team & 1) << 56) |
            (std::uint64_t(kind & 0xF) << 48) |
            std::uint64_t(def);
    }

    std::uint64_t NextItemId()
    {
        const std::uint64_t acc = GameInv::AccountId();
        const std::uint32_t low = 0x80000000u | (g_counter++);
        return (acc << 32) | low;
    }

    template <class T>
    void HashCombine(std::uint64_t& h, const T& v)
    {
        h ^= std::hash<T>{}(v)+0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
    }

    std::uint64_t HashSkin(const Config::item_skin_t& s)
    {
        std::uint64_t h = 1469598103934665603ull;
        HashCombine(h, s.enabled);
        HashCombine(h, s.paintKit);
        HashCombine(h, s.seed);
        HashCombine(h, s.wear);
        HashCombine(h, s.statTrakEnabled);
        HashCombine(h, s.statTrakKills);
        HashCombine(h, s.customName);
        HashCombine(h, s.keychain.enabled);
        HashCombine(h, s.keychain.id);
        HashCombine(h, s.keychain.seed);
        HashCombine(h, s.keychain.offsetX);
        HashCombine(h, s.keychain.offsetY);
        HashCombine(h, s.keychain.offsetZ);

        for (const auto& st : s.stickers)
        {
            HashCombine(h, st.enabled);
            HashCombine(h, st.kit);
            HashCombine(h, st.wear);
            HashCombine(h, st.scale);
            HashCombine(h, st.rotation);
            HashCombine(h, st.offsetX);
            HashCombine(h, st.offsetY);
        }
        return h;
    }

    bool BuildNewItem(std::uint16_t def, const Config::item_skin_t& s, int kind, GameInv::NewItem& out)
    {
        out = {};
        out.id = NextItemId();
        out.definition = def;
        out.paintKit = s.paintKit;
        out.seed = s.seed;
        out.wear = std::clamp(s.wear, 0.0001f, 1.0f);
        out.statTrak = s.statTrakEnabled;
        out.statTrakKills = s.statTrakKills;
        out.customName = s.customName;

        if (kind == 1 || kind == 2)
        {
            out.quality = 3; // Unusual (★)
            out.rarity = 5;
        }
        else if (s.statTrakEnabled)
        {
            out.quality = 9; // Strange (StatTrak)
            out.rarity = 6;
        }
        else
        {
            out.quality = 4; // Unique
            out.rarity = 6;
        }

        for (int i = 0; i < 5 && i < GameInv::STICKER_SLOTS; ++i)
        {
            const auto& st = s.stickers[i];
            if (!st.enabled || st.kit <= 0)
                continue;

            GameInv::StickerSlot slot{};
            slot.kit = st.kit;
            slot.wear = st.wear;
            slot.rotation = st.rotation;
            slot.offsetX = st.offsetX;
            slot.offsetY = st.offsetY;
            slot.schema = -1;
            out.stickers[i] = slot;
        }

        if (s.keychain.enabled && s.keychain.id > 0)
        {
            out.keychain = s.keychain.id;
            out.keychainSeed = s.keychain.seed;
            out.keychainX = s.keychain.offsetX;
            out.keychainY = s.keychain.offsetY;
            out.keychainZ = s.keychain.offsetZ;
        }

        return true;
    }

    const char* TeamStr(int team)
    {
        return team == Config::TEAM_T ? "t" : "ct";
    }

    std::string ResolveSlot(std::uint64_t id, int kind, int team, std::uint16_t def)
    {
        std::string slot = GameInv::DefaultSlot(id);
        if (!slot.empty())
            return slot;

        if (kind == 1) return "melee";
        if (kind == 2) return "clothing_hands";
        if (kind == 4) return "musickit";
        if (kind == 3) return (team == Config::TEAM_T) ? "agent_t" : "agent_ct";
        return {};
    }

    void RemoveEntry(int team, CreatedEntry& e)
    {
        if (e.id != 0)
            GameInv::RemoveItem(e.id);

        // Если предмет был внешним/стоковым — не трогаем слот, CS2 сам его выбрала.
        if (!e.slot.empty() && !e.external)
            GameInv::LoadoutEquip(TeamStr(team), 0, e.slot.c_str());
    }

    void CleanupTeam(int team, int kind, const std::unordered_map<std::uint16_t, bool>& keepDefs)
    {
        for (auto it = g_created.begin(); it != g_created.end();)
        {
            const std::uint64_t key = it->first;
            const int t = int((key >> 56) & 1);
            const int k = int((key >> 48) & 0xF);
            const std::uint16_t def = std::uint16_t(key & 0xFFFF);

            if (t == team && k == kind && !keepDefs.count(def))
            {
                RemoveEntry(team, it->second);
                it = g_created.erase(it);
            }
            else
            {
                ++it;
            }
        }
    }

    void SyncOne(int team, int kind, std::uint16_t def, const Config::item_skin_t& cfg)
    {
        const std::uint64_t key = MakeKey(team, kind, def);

        bool hasSticker = false;
        for (const auto& st : cfg.stickers)
        {
            if (st.enabled && st.kit > 0)
            {
                hasSticker = true;
                break;
            }
        }

        bool want = false;
        if (kind == 1 || kind == 2 || kind == 3 || kind == 4)
        {
            // Ножи/перчатки/агенты/музыка: если def не 0 — значит выбранный предмет.
            want = def != 0;
        }
        else
        {
            want = cfg.enabled &&
                (cfg.paintKit > 0 || !cfg.customName.empty() || cfg.statTrakEnabled ||
                    cfg.keychain.enabled || hasSticker);
        }

        auto it = g_created.find(key);

        if (!want)
        {
            if (it != g_created.end())
            {
                RemoveEntry(team, it->second);
                g_created.erase(it);
            }
            return;
        }

        const std::uint64_t h = HashSkin(cfg);
        if (it != g_created.end() && it->second.hash == h)
            return;

        if (it != g_created.end())
        {
            RemoveEntry(team, it->second);
            g_created.erase(it);
        }

        GameInv::NewItem ni{};
        BuildNewItem(def, cfg, kind, ni);
        if (!GameInv::CreateItem(ni))
            return;

        const std::string slot = ResolveSlot(ni.id, kind, team, def);
        if (!slot.empty())
            GameInv::LoadoutEquip(TeamStr(team), ni.id, slot.c_str());

        g_created[key] = CreatedEntry{ ni.id, slot, h, false };
    }

    void SyncTeam(int team)
    {
        Config::skin_changer_t& lo = Config::GameLiveForTeam(team);

        // Оружие
        {
            std::unordered_map<std::uint16_t, bool> keep;
            for (const auto& [def, cfg] : lo.weapons)
            {
                keep[def] = true;
                SyncOne(team, 0, def, cfg);
            }
            CleanupTeam(team, 0, keep);
        }

        // Нож
        {
            std::unordered_map<std::uint16_t, bool> keep;
            const std::uint16_t def = lo.knifeDefinition;
            if (def != 0)
            {
                keep[def] = true;
                Config::item_skin_t cfg{};
                auto it = lo.knives.find(def);
                if (it != lo.knives.end())
                    cfg = it->second;
                SyncOne(team, 1, def, cfg);
            }
            CleanupTeam(team, 1, keep);
        }

        // Перчатки
        {
            std::unordered_map<std::uint16_t, bool> keep;
            const std::uint16_t def = lo.gloveDefinition;
            if (def != 0)
            {
                keep[def] = true;
                Config::item_skin_t cfg{};
                auto it = lo.gloves.find(def);
                if (it != lo.gloves.end())
                    cfg = it->second;
                SyncOne(team, 2, def, cfg);
            }
            CleanupTeam(team, 2, keep);
        }

        // Агент
        {
            std::unordered_map<std::uint16_t, bool> keep;
            const std::uint16_t def = lo.agentDefinition;
            if (def != 0)
            {
                keep[def] = true;
                Config::item_skin_t cfg{};
                cfg.enabled = true;
                SyncOne(team, 3, def, cfg);
            }
            CleanupTeam(team, 3, keep);
        }

        // Music kit
        {
            std::unordered_map<std::uint16_t, bool> keep;
            const std::uint16_t def = static_cast<std::uint16_t>(lo.musicKitId);
            if (def != 0)
            {
                keep[def] = true;
                Config::item_skin_t cfg{};
                cfg.enabled = true;
                SyncOne(team, 4, def, cfg);
            }
            CleanupTeam(team, 4, keep);
        }
    }
}

namespace InventorySync
{
    void Initialize()
    {
        if (!GameInv::Initialize())
        {
            // GameInv::LastError() можно вывести в лог
        }
    }

    void Run()
    {
        if (!GameInv::InventoryReady())
            return;

        SyncGuard guard;
        SyncTeam(Config::TEAM_CT);
        SyncTeam(Config::TEAM_T);
    }

    void ForceRebuild()
    {
        SyncGuard guard;
        for (auto& [key, entry] : g_created)
        {
            if (entry.id != 0)
                GameInv::RemoveItem(entry.id);
        }
        g_created.clear();
    }

    bool IsSyncing()
    {
        return g_syncing;
    }

    void NotifyExternalEquip(int team, int kind, std::uint16_t def, std::uint64_t id, const std::string& slot)
    {
        if (team < 0 || team > 1)
            return;

        Config::skin_changer_t& lo = Config::GameLiveForTeam(team);

        Config::item_skin_t cfg{};
        if (kind == 0)
        {
            auto it = lo.weapons.find(def);
            if (it != lo.weapons.end())
                cfg = it->second;
        }
        else if (kind == 1)
        {
            auto it = lo.knives.find(def);
            if (it != lo.knives.end())
                cfg = it->second;
        }
        else if (kind == 2)
        {
            auto it = lo.gloves.find(def);
            if (it != lo.gloves.end())
                cfg = it->second;
        }
        else if (kind == 3)
        {
            cfg.enabled = (lo.agentDefinition == def);
        }
        else if (kind == 4)
        {
            cfg.enabled = (lo.musicKitId == def);
        }

        const std::uint64_t h = HashSkin(cfg);
        const std::uint64_t key = MakeKey(team, kind, def);
        const bool ours = (id != 0) && GameInv::HasItem(id);

        if (ours)
            g_created[key] = CreatedEntry{ id, slot, h, false };
        else
            g_created[key] = CreatedEntry{ 0, slot, h, true };
    }
}