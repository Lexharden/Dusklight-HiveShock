// =============================================================================
// HiveShock Mod for Dusklight v2.0.0
// menu.cpp — In-game menu (implementation)
//
// Every option is bound straight to its config var, so saving, the "modified"
// mark and applying the change are handled by the host and settings.cpp.
//
// A build callback that returns anything but MOD_OK disables the whole mod, so
// a control that can't be added is only logged.
//
// Copyright (c) 2026 HiveShock Contributors — MIT License
// =============================================================================
#include "menu.hpp"

#include "effects.hpp"
#include "logging.hpp"
#include "settings.hpp"

#include <mods/svc/ui.h>

#include <iterator>

namespace hiveshock {
namespace {

UiWindowHandle g_window = 0;

// Text rows refreshed every frame. Valid only until their tab is rebuilt.
UiElementHandle g_connectionText = 0;
UiElementHandle g_panelText      = 0;
UiElementHandle g_enemyText      = 0;
UiElementHandle g_commandText    = 0;
UiElementHandle g_lastText       = 0;

// --- Small builders ----------------------------------------------------------

void add(UiElementHandle pane, const UiControlDesc& desc) {
    if (svc_ui->pane_add_control(mod_ctx, pane, &desc, nullptr) != MOD_OK) {
        DUSK_LOG_WARN("[HiveShock] Menu control '%s' could not be added", desc.label);
    }
}

UiControlDesc bound(UiControlKind kind, const char* label, ConfigVarHandle var, const char* help) {
    UiControlDesc d = UI_CONTROL_DESC_INIT;
    d.kind       = kind;
    d.label      = label;
    d.help_rml   = help;
    d.binding    = UI_BINDING_CONFIG_VAR;
    d.config_var = var;
    return d;
}

void addToggle(UiElementHandle pane, const char* label, ConfigVarHandle var, const char* help,
               UiPredicateFn disabled = nullptr) {
    UiControlDesc d = bound(UI_CONTROL_TOGGLE, label, var, help);
    d.is_disabled = disabled;
    add(pane, d);
}

void addNumber(UiElementHandle pane, const char* label, ConfigVarHandle var, int min, int max, int step,
               const char* suffix, const char* help, UiPredicateFn disabled = nullptr) {
    UiControlDesc d = bound(UI_CONTROL_NUMBER, label, var, help);
    d.min         = min;
    d.max         = max;
    d.step        = step;
    d.suffix      = suffix;
    d.is_disabled = disabled;
    add(pane, d);
}

void addButton(UiElementHandle pane, const char* label, UiPressedFn pressed, const char* help) {
    UiControlDesc d = UI_CONTROL_DESC_INIT;
    d.kind       = UI_CONTROL_BUTTON;
    d.label      = label;
    d.help_rml   = help;
    d.on_pressed = pressed;
    add(pane, d);
}

void section(UiElementHandle pane, const char* title) {
    svc_ui->pane_add_section(mod_ctx, pane, title);
}

UiElementHandle text(UiElementHandle pane, const std::string& value) {
    UiElementHandle out = 0;
    svc_ui->pane_add_text(mod_ctx, pane, value.c_str(), &out);
    return out;
}

void setText(UiElementHandle elem, const std::string& value) {
    if (elem != 0) {
        svc_ui->elem_set_text(mod_ctx, elem, value.c_str());
    }
}

// --- Live texts --------------------------------------------------------------

std::string enemySummary() {
    const EffectDispatcher* fx = menuEffects();
    if (fx == nullptr) {
        return "-";
    }
    const SpawnStats& s = fx->stats();
    std::string out = "Alive " + std::to_string(s.field.alive) + "  |  Waiting " + std::to_string(s.waiting) +
                      "  |  Spawned " + std::to_string(s.spawned) + " of " + std::to_string(s.total) +
                      "  |  Defeated " + std::to_string(s.defeated);
    if (s.failed > 0) {
        out += "  |  Failed " + std::to_string(s.failed);
    }
    if (settings().limits) {
        out += "  |  Load " + std::to_string(s.field.ordinaryLoad) + "/" + std::to_string(settings().maxLoad) +
               ", elite " + std::to_string(s.field.eliteLoad) + " (reserve " +
               std::to_string(settings().eliteReserve) + ")";
    } else {
        out += "  |  Limits off";
    }
    if (s.waiting > 0 && s.gameBusy) {
        out += "  |  Waiting because: the game is paused, loading or in a cutscene";
    } else if (s.waiting > 0 && s.blockedBy != admission::Verdict::Admit) {
        out += "  |  Waiting because: " + std::string(admission::describe(s.blockedBy));
    }
    return out;
}

// --- Predicates and buttons --------------------------------------------------

bool limitsOff(ModContext*, void*) { return !settings().limits; }
// With "leave behind" on, dying already removes them: continuing reloads the scene.
bool leftBehind(ModContext*, void*) { return settings().despawnOnZoneChange; }

void onClearEnemies(ModContext*, void*) {
    if (EffectDispatcher* fx = menuEffects()) {
        fx->clearEnemies();
    }
}

void onClearQueue(ModContext*, void*) {
    if (EffectDispatcher* fx = menuEffects()) {
        fx->clearQueue();
    }
}

void onResetStats(ModContext*, void*) {
    if (EffectDispatcher* fx = menuEffects()) {
        fx->resetStats();
    }
}

// --- Tabs --------------------------------------------------------------------

ModResult buildConnection(ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle, void*, ModError*) {
    const SettingVars& v = settingVars();
    section(left, "Status");
    g_connectionText = text(left, menuStatus().connection);

    section(left, "Server");
    addToggle(left, "Enable HiveShock", v.enabled,
              "Listens for the effects sent by the HiveShock app. With it off, the enemies and effects already in "
              "the game carry on.");
    static const char* const kAccess[] = {"Local network", "This PC only"};
    UiControlDesc access = bound(UI_CONTROL_DROPDOWN, "Who can connect", v.access,
                                 "Local network: the app can run on a phone or another PC. Anyone on that network "
                                 "can send effects, delete_save included, unless you set a token.<br/><br/>"
                                 "This PC only: nothing outside this computer can connect.");
    access.options      = kAccess;
    access.option_count = std::size(kAccess);
    add(left, access);
    addNumber(left, "Port", v.port, 1024, 65535, 1, nullptr,
              "Must be the game port set in the HiveShock app (43000 by default). Change it if another program or "
              "another HiveShock game is using it.");
    UiControlDesc token = bound(UI_CONTROL_STRING, "Token", v.token,
                                "Optional password. When set, only JSON commands with the same \"token\" are "
                                "accepted. Leave it empty if your app does not send one.");
    token.max_length = 64;
    add(left, token);
    addNumber(left, "Event port", v.eventPort, 1024, 65535, 1, nullptr,
              "Where the game tells the app, on this PC, that Link has died (43002 by default).");
    return MOD_OK;
}

ModResult updateConnectionTab(ModContext*, void*, ModError*) {
    setText(g_connectionText, menuStatus().connection);
    return MOD_OK;
}

ModResult buildEnemies(ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle, void*, ModError*) {
    const SettingVars& v = settingVars();
    section(left, "Limits");
    addToggle(left, "Use enemy limits", v.limits,
              "On: enemies that do not fit wait in a queue and enter as others are defeated. None is lost.<br/><br/>"
              "Off: the limits below are ignored and every enemy enters at once. Many together can lower the frame "
              "rate or make the game unstable. Only a safety cap of 128 stays.");
    addNumber(left, "Enemy load", v.maxLoad, 4, 100, 1, " pts",
              "How much can be alive at once. Small enemies (Keese, Chuchu) use 1 point, common ones (Bokoblin, "
              "Bulblin) 2, elites 3 or more (Lizalfos, Wolfos, Gibdo 3, Darknut 4, Puppet Zelda 6).",
              limitsOff);
    addNumber(left, "Elite reserve", v.eliteReserve, 0, 40, 1, " pts",
              "Extra points only elite enemies can use, so the first ones do not wait for ordinary enemies to be "
              "defeated. 0 turns it off.",
              limitsOff);
    addToggle(left, "Elites first", v.elitePriority,
              "Elite enemies go ahead of the ordinary ones in the queue, and the room that frees up is kept for "
              "them.",
              limitsOff);
    addNumber(left, "Most enemies alive", v.maxAlive, 1, 100, 1, nullptr,
              "Viewer enemies alive at once, whatever their points.", limitsOff);
    addNumber(left, "Most enemies around Link", v.maxNearby, 1, 120, 1, nullptr,
              "Counts the game's own enemies near Link too. One viewer enemy is always allowed, so the queue never "
              "gets stuck.",
              limitsOff);

    section(left, "Behaviour");
    addToggle(left, "Leave them behind on zone change", v.despawnOnZoneChange,
              "On: the living enemies disappear when Link goes to another room or area and count as defeated.<br/>"
              "<br/>Off: they follow Link. The queue carries on either way.");
    addToggle(left, "Defeat them when Link dies", v.defeatOnDeath,
              "Only matters when the enemies follow Link: the living ones are removed when he dies instead of "
              "coming back with him.",
              leftBehind);

    section(left, "Display");
    addToggle(left, "Viewer names", v.nametags, "Shows who sent each enemy above its head.");
    addToggle(left, "On-screen counter", v.counter,
              "Shows the enemies alive, waiting and defeated at the left of the screen.");
    return MOD_OK;
}

ModResult buildEffects(ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle, void*, ModError*) {
    struct Row {
        const char* label;
        const char* help;
    };
    static constexpr std::array<Row, kCategoryCount> kRows = {{
        {"Enemies", "Single enemies, random_enemy, bokoblin_army and bee_swarm."},
        {"Animals", "Cuccos and Ordon goats, alone or in armies. They do not use the enemy limits."},
        {"Items and fairies", "Rupees, hearts, pots, fairies and the Great Fairy."},
        {"Health, rupees and hits", "heal, damage, kill, rupees, lantern oil, knockback and explosions."},
        {"Link", "Wolf form, iron boots, Epona, tiny and giant Link."},
        {"Reset and delete save",
         "reset returns to the menu. delete_save erases the save file in use and <b>cannot be undone</b>. Both are "
         "allowed by default; turn this off to block them."},
    }};
    section(left, "Allowed effects");
    for (size_t i = 0; i < kCategoryCount; ++i) {
        addToggle(left, kRows[i].label, settingVars().categories[i], kRows[i].help);
    }
    section(left, "Pace");
    addNumber(left, "Gap between effects", settingVars().minGapMs, 0, 10000, 100, " ms",
              "Spaces out a burst of effects. Enemies are not affected: they have their own queue.");
    return MOD_OK;
}

std::string commandSummary(const MenuStatus& s) {
    return "Received " + std::to_string(s.received) + "  |  Done " + std::to_string(s.executed) + "  |  Rejected " +
           std::to_string(s.rejected) + "  |  Waiting " + std::to_string(s.waiting);
}

std::string lastSummary(const MenuStatus& s) {
    return "Last effect: " + (s.lastEffect.empty() ? "-" : s.lastEffect) +
           (s.lastRejected.empty() ? "" : "  |  Last rejection: " + s.lastRejected);
}

ModResult buildActivity(ModContext*, UiWindowHandle, UiElementHandle left, UiElementHandle, void*, ModError*) {
    const MenuStatus s = menuStatus();
    section(left, "Enemies");
    g_enemyText = text(left, enemySummary());
    addButton(left, "Remove living enemies", onClearEnemies,
              "Removes the viewers' enemies and animals in the game. The ones waiting will still come.");
    addButton(left, "Empty the queue", onClearQueue, "Forgets the enemies still waiting to enter.");
    addButton(left, "Reset counter", onResetStats, "Starts counting again. Living and waiting enemies stay counted.");
    section(left, "Commands");
    g_commandText = text(left, commandSummary(s));
    g_lastText    = text(left, lastSummary(s));
    return MOD_OK;
}

ModResult updateActivity(ModContext*, void*, ModError*) {
    const MenuStatus s = menuStatus();
    setText(g_enemyText, enemySummary());
    setText(g_commandText, commandSummary(s));
    setText(g_lastText, lastSummary(s));
    return MOD_OK;
}

// --- Window, menu bar tab, Mods panel ----------------------------------------

void onWindowClosed(ModContext*, UiWindowHandle, void*) {
    g_window = 0;
    g_connectionText = g_enemyText = g_commandText = g_lastText = 0;
}

void openWindow(ModContext*, void*) {
    if (g_window != 0) {
        return;
    }
    UiTabDesc tabs[4] = {UI_TAB_DESC_INIT, UI_TAB_DESC_INIT, UI_TAB_DESC_INIT, UI_TAB_DESC_INIT};
    tabs[0].title  = "Connection";
    tabs[0].build  = buildConnection;
    tabs[0].update = updateConnectionTab;
    tabs[1].title  = "Enemies";
    tabs[1].build  = buildEnemies;
    tabs[2].title  = "Effects";
    tabs[2].build  = buildEffects;
    tabs[3].title  = "Activity";
    tabs[3].build  = buildActivity;
    tabs[3].update = updateActivity;

    UiWindowDesc window = UI_WINDOW_DESC_INIT;
    window.tabs      = tabs;
    window.tab_count = std::size(tabs);
    window.on_closed = onWindowClosed;
    if (svc_ui->window_push(mod_ctx, &window, &g_window) != MOD_OK) {
        g_window = 0;
        DUSK_LOG_WARN("[HiveShock] The menu window could not be opened");
    }
}

ModResult buildPanel(ModContext*, UiElementHandle panel, void*, ModError*) {
    g_panelText = text(panel, menuStatus().connection);
    addButton(panel, "HiveShock settings", openWindow, nullptr);
    return MOD_OK;
}

ModResult updatePanel(ModContext*, void*, ModError*) {
    setText(g_panelText, menuStatus().connection);
    return MOD_OK;
}

} // namespace

bool initMenu() {
    UiModsPanelDesc panel = UI_MODS_PANEL_DESC_INIT;
    panel.build  = buildPanel;
    panel.update = updatePanel;
    const bool panelOk = svc_ui->register_mods_panel(mod_ctx, &panel) == MOD_OK;

    UiMenuTabDesc tab = UI_MENU_TAB_DESC_INIT;
    tab.label       = "HiveShock";
    tab.on_selected = openWindow;
    UiMenuTabHandle handle = 0;
    return svc_ui->register_menu_tab(mod_ctx, &tab, &handle) == MOD_OK && panelOk;
}

} // namespace hiveshock
