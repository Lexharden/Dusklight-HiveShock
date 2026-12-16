// =============================================================================
// HiveShock Mod for Dusklight v2.0.0
// settings.hpp — Player-facing options (persisted through ConfigService)
//
// The values live in Dusklight's config.json as "mod.com_hiveshock_interactive.*".
// settings() is a cached copy refreshed whenever a var changes, so reading it
// is free. Game thread only: the network thread gets its own copy of what it
// needs when the server starts (see NetBridge::Config).
//
// Copyright (c) 2026 HiveShock Contributors — MIT License
// =============================================================================
#pragma once

#include <mods/svc/config.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

namespace hiveshock {

/// Groups of commands that can be switched off from the menu.
enum class Category : uint8_t {
    Enemies,
    Animals,
    Items,
    Player, // health, rupees, oil, knockback, explosions
    Link,   // transformation, equipment, size, Epona
    Game,   // reset, delete_save
    Count,
    Control = Count, // clear_enemies, clear_queue, hs_status: always allowed
};
inline constexpr size_t kCategoryCount = static_cast<size_t>(Category::Count);

/// Values of the "access" option (index into the menu's dropdown).
enum class Access : int { LocalNetwork = 0, ThisPcOnly = 1 };

struct Settings {
    // Connection
    bool        enabled{true};
    int         port{43000};
    Access      access{Access::LocalNetwork};
    std::string token;
    int         eventPort{43002};

    // Enemy limits (see admission.hpp)
    bool limits{true}; // off = every enemy enters at once, only the engine safety cap applies
    int  maxLoad{14};
    int  eliteReserve{10};
    bool elitePriority{true};
    int  maxAlive{32};
    int  maxNearby{40};

    // Enemy behaviour / display
    bool despawnOnZoneChange{true};
    bool defeatOnDeath{false};
    bool nametags{true};
    bool counter{false};

    // Effects
    int                              minGapMs{0};
    std::array<bool, kCategoryCount> categories{};

    bool allows(Category c) const {
        return c == Category::Control || categories[static_cast<size_t>(c)];
    }
};

/// Config var handles, for the menu to bind its controls to.
struct SettingVars {
    ConfigVarHandle enabled{}, port{}, access{}, token{}, eventPort{};
    ConfigVarHandle limits{}, maxLoad{}, eliteReserve{}, elitePriority{}, maxAlive{}, maxNearby{};
    ConfigVarHandle despawnOnZoneChange{}, defeatOnDeath{}, nametags{}, counter{};
    ConfigVarHandle minGapMs{};
    std::array<ConfigVarHandle, kCategoryCount> categories{};
};

/// Registers every var and loads the saved values. Call once from mod_initialize().
bool initSettings();

const Settings&    settings();
const SettingVars& settingVars();

/// True once after an option that needs the TCP server restarted has changed.
bool takeConnectionDirty();

} // namespace hiveshock
