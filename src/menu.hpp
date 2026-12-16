// =============================================================================
// HiveShock Mod for Dusklight v2.0.0
// menu.hpp — In-game menu: "HiveShock" tab in the menu bar and Mods panel
//
// Copyright (c) 2026 HiveShock Contributors — MIT License
// =============================================================================
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace hiveshock {

class EffectDispatcher;

/// Registers the menu bar tab and the Mods window panel. Needs initSettings().
bool initMenu();

/// Live state shown in the menu. Implemented in mod.cpp, which owns it.
struct MenuStatus {
    std::string connection;
    uint64_t    received{0};
    uint64_t    executed{0};
    uint64_t    rejected{0};
    size_t      waiting{0}; // commands, not enemies
    std::string lastEffect;
    std::string lastRejected;
};
MenuStatus        menuStatus();
EffectDispatcher* menuEffects();

} // namespace hiveshock
