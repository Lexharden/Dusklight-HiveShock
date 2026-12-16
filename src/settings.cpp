// =============================================================================
// HiveShock Mod for Dusklight v2.0.0
// settings.cpp — Player-facing options (implementation)
//
// Copyright (c) 2026 HiveShock Contributors — MIT License
// =============================================================================
#include "settings.hpp"
#include "logging.hpp"

#include <algorithm>
#include <vector>

namespace hiveshock {
namespace {

Settings    g_settings;
SettingVars g_vars;
bool        g_connectionDirty = false;

constexpr std::array<const char*, kCategoryCount> kCategoryVarNames = {
    "cat_enemies", "cat_animals", "cat_items", "cat_player", "cat_link", "cat_game",
};

bool getBool(ConfigVarHandle var, bool fallback) {
    bool v = fallback;
    return svc_config->get_bool(mod_ctx, var, &v) == MOD_OK ? v : fallback;
}

/// Clamped: config.json can be edited by hand, and --cvar can set anything.
int getInt(ConfigVarHandle var, int fallback, int lo, int hi) {
    int64_t v = fallback;
    if (svc_config->get_int(mod_ctx, var, &v) != MOD_OK) {
        v = fallback;
    }
    return static_cast<int>(std::clamp<int64_t>(v, lo, hi));
}

std::string getString(ConfigVarHandle var) {
    size_t len = 0;
    if (svc_config->get_string(mod_ctx, var, nullptr, 0, &len) != MOD_OK || len == 0) {
        return {};
    }
    std::vector<char> buf(len + 1, '\0');
    if (svc_config->get_string(mod_ctx, var, buf.data(), buf.size(), &len) != MOD_OK) {
        return {};
    }
    return std::string(buf.data(), len);
}

void reload() {
    const Settings def;
    Settings s;
    s.enabled   = getBool(g_vars.enabled, def.enabled);
    s.port      = getInt(g_vars.port, def.port, 1024, 65535);
    s.access    = static_cast<Access>(getInt(g_vars.access, static_cast<int>(def.access), 0, 1));
    s.token     = getString(g_vars.token);
    s.eventPort = getInt(g_vars.eventPort, def.eventPort, 1024, 65535);

    s.limits        = getBool(g_vars.limits, def.limits);
    s.maxLoad       = getInt(g_vars.maxLoad, def.maxLoad, 4, 100);
    s.eliteReserve  = getInt(g_vars.eliteReserve, def.eliteReserve, 0, 40);
    s.elitePriority = getBool(g_vars.elitePriority, def.elitePriority);
    s.maxAlive      = getInt(g_vars.maxAlive, def.maxAlive, 1, 100);
    s.maxNearby     = getInt(g_vars.maxNearby, def.maxNearby, 1, 120);

    s.despawnOnZoneChange = getBool(g_vars.despawnOnZoneChange, def.despawnOnZoneChange);
    s.defeatOnDeath       = getBool(g_vars.defeatOnDeath, def.defeatOnDeath);
    s.nametags            = getBool(g_vars.nametags, def.nametags);
    s.counter             = getBool(g_vars.counter, def.counter);

    s.minGapMs = getInt(g_vars.minGapMs, def.minGapMs, 0, 10000);
    for (size_t i = 0; i < kCategoryCount; ++i) {
        s.categories[i] = getBool(g_vars.categories[i], true);
    }

    if (s.enabled != g_settings.enabled || s.port != g_settings.port || s.access != g_settings.access ||
        s.token != g_settings.token || s.eventPort != g_settings.eventPort) {
        g_connectionDirty = true;
    }
    g_settings = std::move(s);
}

void onChanged(ModContext*, ConfigVarHandle, const ConfigVarValue*, const ConfigVarValue*, void*) {
    reload();
}

bool addVar(const ConfigVarDesc& desc, ConfigVarHandle& out) {
    if (svc_config->register_var(mod_ctx, &desc, &out) != MOD_OK) {
        DUSK_LOG_ERROR("[HiveShock] Could not register option '%s'", desc.name);
        return false;
    }
    svc_config->subscribe(mod_ctx, out, onChanged, nullptr, nullptr);
    return true;
}

bool addBool(const char* name, bool def, ConfigVarHandle& out) {
    ConfigVarDesc d = CONFIG_VAR_DESC_INIT;
    d.name = name;
    d.type = CONFIG_VAR_BOOL;
    d.default_bool = def;
    return addVar(d, out);
}

bool addInt(const char* name, int def, ConfigVarHandle& out) {
    ConfigVarDesc d = CONFIG_VAR_DESC_INIT;
    d.name = name;
    d.type = CONFIG_VAR_INT;
    d.default_int = def;
    return addVar(d, out);
}

bool addString(const char* name, ConfigVarHandle& out) {
    ConfigVarDesc d = CONFIG_VAR_DESC_INIT;
    d.name = name;
    d.type = CONFIG_VAR_STRING;
    return addVar(d, out);
}

} // namespace

bool initSettings() {
    const Settings def;
    bool ok = true;
    // "enabled" is reserved by the mod loader, hence "server_enabled".
    ok &= addBool("server_enabled", def.enabled, g_vars.enabled);
    ok &= addInt("port", def.port, g_vars.port);
    ok &= addInt("access", static_cast<int>(def.access), g_vars.access);
    ok &= addString("token", g_vars.token);
    ok &= addInt("event_port", def.eventPort, g_vars.eventPort);

    ok &= addBool("limits", def.limits, g_vars.limits);
    ok &= addInt("max_load", def.maxLoad, g_vars.maxLoad);
    ok &= addInt("elite_reserve", def.eliteReserve, g_vars.eliteReserve);
    ok &= addBool("elite_priority", def.elitePriority, g_vars.elitePriority);
    ok &= addInt("max_alive", def.maxAlive, g_vars.maxAlive);
    ok &= addInt("max_nearby", def.maxNearby, g_vars.maxNearby);

    ok &= addBool("despawn_on_zone_change", def.despawnOnZoneChange, g_vars.despawnOnZoneChange);
    ok &= addBool("defeat_on_death", def.defeatOnDeath, g_vars.defeatOnDeath);
    ok &= addBool("nametags", def.nametags, g_vars.nametags);
    ok &= addBool("counter", def.counter, g_vars.counter);

    ok &= addInt("min_gap_ms", def.minGapMs, g_vars.minGapMs);
    for (size_t i = 0; i < kCategoryCount; ++i) {
        ok &= addBool(kCategoryVarNames[i], true, g_vars.categories[i]);
    }

    reload();
    g_connectionDirty = true; // the first start goes through the same path as a change
    return ok;
}

const Settings&    settings() { return g_settings; }
const SettingVars& settingVars() { return g_vars; }

bool takeConnectionDirty() {
    const bool dirty  = g_connectionDirty;
    g_connectionDirty = false;
    return dirty;
}

} // namespace hiveshock
