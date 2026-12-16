// =============================================================================
// HiveShock Mod for Dusklight v2.0.0
// mod.cpp — Main entry point & lifecycle
//
// This is the root translation unit for HiveShock.  It:
//   1. Declares mod metadata via DEFINE_MOD().
//   2. Imports the LogService for isolated HiveShock logging.
//   3. Registers the options and the menu, and runs the NetBridge TCP server
//      on a background thread as they say.
//   4. Installs a pre-hook on fapGm_Execute to drain the command queue
//      and dispatch effects exclusively on the main thread.
//   5. Provides a clean shutdown path that tears down the server and
//      removes hooks before the mod is unloaded.
//
// Copyright (c) 2026 HiveShock Contributors — MIT License
// =============================================================================

// --- Mod SDK boilerplate (must come first) ---
#include <mods/api.h>
#include <mods/service.hpp>
#include <mods/svc/log.h>
#include <mods/svc/log.hpp>
#include <mods/svc/hook.h>
#include <mods/svc/hook.hpp>
#include <mods/svc/host.h>
#include <mods/svc/config.h>
#include <mods/svc/ui.h>

// --- HiveShock modules ---
#include "logging.hpp"
#include "net_bridge.hpp"
#include "effects.hpp"
#include "menu.hpp"
#include "settings.hpp"

// --- Engine headers (for the hooked function signature) ---
#include "f_ap/f_ap_game.h"           // fapGm_Execute
#include "d/d_com_inf_game.h"         // dComIfGp_getPlayer
#include "d/d_meter2.h"               // dMeter2_c::_draw — donor-nametag hook target
#include "d/actor/d_a_alink.h"        // daAlink_c — Link weight hook targets

// --- Crash handler (MUST come after engine headers to avoid Windows.h macro collisions) ---
#include "crash_handler.hpp"

// --- Standard library ---
#include <atomic>
#include <chrono>
#include <deque>
#include <memory>
#include <string>
#include <thread>
#include <vector>

// =============================================================================
// Mod metadata — DEFINE_MOD() emits the required mod_ctx / mod_meta symbols.
// =============================================================================
DEFINE_MOD();

// =============================================================================
// Service imports
// =============================================================================
IMPORT_SERVICE(LogService, svc_log);
IMPORT_SERVICE(HookService, svc_hook);
IMPORT_SERVICE(ConfigService, svc_config); // settings.cpp
IMPORT_SERVICE(UiService, svc_ui);         // menu.cpp
#ifndef _WIN32
// Linux/macOS only: HostService::data_dir (minor 2) gives a writable folder for
// the forensic/crash logs. Optional so an older host still loads the mod; the
// logs then fall back to the Dusklight user folder (see crash_handler.hpp).
IMPORT_OPTIONAL_SERVICE(HostService, svc_host);
#endif

// =============================================================================
// Hook declaration — we intercept the main game-loop tick function so we can
// drain the command queue and dispatch effects on the main thread.
// =============================================================================
DEFINE_HOOK(&fapGm_Execute, HiveShockTick);

// =============================================================================
// Second hook — donor-nametag drawing. Ported from tiktok_bridge
// (dusklight_1.4.1): the 2D drawlist is reset every frame, and dMeter2_c's
// draw happens right after that reset, which is the only point where an
// entry queued into it actually survives to that frame's Painter pass.
// Queuing nametags from the regular per-frame HiveShockTick hook above is
// too early — see EffectDispatcher::submitNametags().
// =============================================================================
DEFINE_HOOK(&dMeter2_c::_draw, MeterDraw);

// =============================================================================
// Link "weight" hooks — make the tiny/giant size effect feel different, not
// just look different. All no-ops (one early return) while the size is 1.0.
// See EffectDispatcher::LinkWeight for the numbers and the reasoning.
//   setNormalSpeedF(i_speed = acceleration/frame, i_deceleration): the walk/run
//     speed integrator. Its two arguments are rewritten in the pre-hook and
//     mMaxSpeed (read inside it) is scaled for the call and restored in the
//     post-hook, so nothing compounds frame to frame.
//   setSpecialGravity(gravity, maxFallSpeed, ...): every gravity change goes
//     through here (initGravity() calls it); post-hook rescales the result.
//   setStepLandVibration(): the engine's landing rumble; giant adds a shake.
// =============================================================================
DEFINE_HOOK(&daAlink_c::setNormalSpeedF, LinkSpeed);
DEFINE_HOOK(&daAlink_c::setSpecialGravity, LinkGravity);
DEFINE_HOOK(&daAlink_c::setStepLandVibration, LinkLand);

// =============================================================================
// Module-level state
// =============================================================================
namespace {

/// TCP server that receives external commands. Null while it is switched off
/// in the menu or its port is not available (see updateConnection()).
std::unique_ptr<hiveshock::NetBridge>       g_netBridge;
std::string                                 g_netError;   ///< Why it could not start, or empty.
std::string                                 g_lanAddress; ///< Cached when the server starts.
std::chrono::steady_clock::time_point       g_nextStartTry{};
constexpr std::chrono::seconds              kStartRetry{3};

/// Totals for the menu. g_netTotals keeps the counts of previous servers.
hiveshock::NetBridge::Stats g_netTotals;
uint64_t                    g_executed = 0;
std::string                 g_lastEffect;

/// Translates commands into in-game effects (spawn, damage, etc.).
std::unique_ptr<hiveshock::EffectDispatcher> g_effects;

/// Scratch buffer reused each frame to avoid per-frame allocations.
std::vector<hiveshock::CommandEvent>         g_frameEvents;

/// Commands waiting for Link to be playable (door, cutscene, pause, menus...)
/// or for the minimum gap between effects. Enemies don't wait here: they have
/// their own queue in EffectDispatcher.
std::deque<hiveshock::CommandEvent>          g_commands;

/// When full the newest command is rejected, never an older one.
constexpr size_t kMaxWaitingCommands = 256;

std::chrono::steady_clock::time_point g_lastEffectTime{};

/// Version string shown in logs; comes from mod.json (see CMakeLists.txt).
constexpr const char* kModVersion = HIVESHOCK_VERSION;

/// Set once in mod_initialize(); every subsequent call into
/// processFrameEvents() is checked against this to guarantee command
/// dispatch never runs off the main thread.
std::thread::id g_mainThreadId{};

/// True once mods::hook::add_pre<HiveShockTick> succeeds. When true,
/// mod_update() skips its own call to processFrameEvents() so the queue is
/// drained exactly once per frame (via the hook) instead of twice.
std::atomic<bool> g_hookInstalled{false};

/// Reentrancy guard: processFrameEvents() must never run concurrently with
/// itself. In practice the hook and mod_update() are both main-thread call
/// sites, but this costs nothing and turns a future regression (e.g. a host
/// SDK change that calls mod_update from a worker thread) into a clean
/// early-return instead of concurrent access to g_effects/m_spawnedEnemies.
std::atomic<bool> g_dispatchBusy{false};

} // anonymous namespace

// =============================================================================
// Hook callback — executes AFTER the original fapGm_Execute.
//
// HookAction return:
//   HOOK_CONTINUE      → continue to call the original function.
//   HOOK_SKIP_ORIGINAL → skip the original (we never want that here).
//
// We use a *pre-hook* that always returns HOOK_CONTINUE so the original game
// loop runs normally; our code executes right before it.  This ensures that
// any actors we spawn are processed by the engine in the same frame's
// fopAcM tick.
// =============================================================================
#if defined(_MSC_VER)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX // avoid Windows.h's min()/max() macros shadowing std::min/std::max — see
                 // the matching comment in crash_handler.hpp
#endif
#include <windows.h>

static bool invokeDispatchSEH(hiveshock::EffectDispatcher* dispatcher,
                             const hiveshock::CommandEvent* evt,
                             hiveshock::EffectResult* outResult) {
    __try {
        *outResult = dispatcher->dispatch(*evt);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
#endif

// =============================================================================
// dispatchOneEvent — SEH/exception-guarded dispatch of a single command.
// Shared by both the fresh-event loop and the deferred-retry loop below so
// the crash-safety wrapping can't drift between the two call sites.
// =============================================================================
static hiveshock::EffectResult dispatchOneEvent(const hiveshock::CommandEvent& evt) {
    hiveshock::EffectResult result{false, "Execution failed"};
#if defined(_MSC_VER)
    if (!invokeDispatchSEH(g_effects.get(), &evt, &result)) {
        HIVESHOCK_TRACE("CRITICAL SEH CAUGHT: cmd='%s' from '%s'",
                       evt.commandId.c_str(), evt.senderName.c_str());
        DUSK_LOG_ERROR("[HiveShock] CRITICAL: Caught Access Violation executing '%s' — Game crash prevented!",
                       evt.commandId.c_str());
        result = {false, "Crash prevented by safety shield"};
    }
#else
    try {
        result = g_effects->dispatch(evt);
    } catch (const std::exception& ex) {
        DUSK_LOG_ERROR("[HiveShock] Exception executing '%s': %s", evt.commandId.c_str(), ex.what());
        result = {false, ex.what()};
    } catch (...) {
        DUSK_LOG_ERROR("[HiveShock] Unknown exception executing '%s'", evt.commandId.c_str());
        result = {false, "Unknown exception"};
    }
#endif
    return result;
}

// =============================================================================
// Command bookkeeping
// =============================================================================
static void rejectCommand(const hiveshock::CommandEvent& evt, const char* why) {
    DUSK_LOG_WARN("[HiveShock] '%s' from '%s' rejected: %s", evt.commandId.c_str(), evt.senderName.c_str(), why);
    g_netTotals.rejected++;
    g_netTotals.lastRejected = why;
}

/// Returns false if the command has to be tried again later.
static bool runCommand(const hiveshock::CommandEvent& evt) {
    HIVESHOCK_CHECKPOINT("runCommand::dispatch");
    const hiveshock::EffectResult result = dispatchOneEvent(evt);
    if (result.deferred) {
        return false;
    }
    if (result.success) {
        DUSK_LOG_INFO("[HiveShock] '%s' from '%s' (amount=%u): %s", evt.commandId.c_str(), evt.senderName.c_str(),
                      evt.amount, result.message);
        g_executed++;
        g_lastEffect = evt.commandId + (evt.senderName.empty() ? "" : " from " + evt.senderName);
    } else {
        rejectCommand(evt, result.message);
    }
    return true;
}

// =============================================================================
// updateConnection — Starts, stops or restarts the TCP server to match the
// settings, and keeps trying while the port is taken by another program. A
// server that can't start is shown in the menu; it never stops the mod.
// =============================================================================
static void updateConnection() {
    const hiveshock::Settings& opt = hiveshock::settings();
    const auto now = std::chrono::steady_clock::now();
    if (hiveshock::takeConnectionDirty()) {
        if (g_netBridge) {
            g_netBridge->stop();
            g_netBridge->pollEvents(g_frameEvents); // already accepted: don't lose them
            const auto stats = g_netBridge->stats();
            g_netTotals.received += stats.received;
            g_netTotals.rejected += stats.rejected;
            g_netBridge.reset();
        }
        g_netError.clear();
        g_nextStartTry = now;
    }
    if (!opt.enabled || g_netBridge || now < g_nextStartTry) {
        return;
    }

    auto bridge = std::make_unique<hiveshock::NetBridge>(hiveshock::NetBridge::Config{
        static_cast<uint16_t>(opt.port), opt.access == hiveshock::Access::LocalNetwork, opt.token,
        static_cast<uint16_t>(opt.eventPort)});
    if (bridge->start()) {
        g_netBridge  = std::move(bridge);
        g_lanAddress = hiveshock::NetBridge::getLocalIPAddress();
        g_netError.clear();
        return;
    }
    if (g_netError != bridge->lastError()) { // log it once, not on every retry
        g_netError = bridge->lastError();
        DUSK_LOG_ERROR("[HiveShock] Server not started: %s. Retrying every %llds.", g_netError.c_str(),
                       static_cast<long long>(kStartRetry.count()));
    }
    g_nextStartTry = now + kStartRetry;
}

// What the menu shows (menu.hpp).
hiveshock::MenuStatus hiveshock::menuStatus() {
    MenuStatus out;
    const Settings& opt = settings();
    const std::string port = std::to_string(opt.port);
    if (!opt.enabled) {
        out.connection = "Off";
    } else if (!g_netBridge) {
        out.connection = "Error: " + (g_netError.empty() ? std::string("starting") : g_netError) + ". Retrying.";
    } else if (opt.access == Access::LocalNetwork) {
        out.connection = "Listening on 127.0.0.1:" + port + " (this PC) and " + g_lanAddress + ":" + port +
                         " (local network)";
    } else {
        out.connection = "Listening on 127.0.0.1:" + port + " (this PC only)";
    }

    NetBridge::Stats net;
    if (g_netBridge) {
        net = g_netBridge->stats();
    }
    out.received     = g_netTotals.received + net.received;
    out.rejected     = g_netTotals.rejected + net.rejected;
    out.executed     = g_executed;
    out.waiting      = g_commands.size();
    out.lastEffect   = g_lastEffect;
    out.lastRejected = g_netTotals.lastRejected.empty() ? net.lastRejected : g_netTotals.lastRejected;
    return out;
}

hiveshock::EffectDispatcher* hiveshock::menuEffects() {
    return g_effects.get();
}

// =============================================================================
// processFrameEvents — Drains pending network commands and dispatches them.
// Safe to call from either onFapGmExecutePre or mod_update.
// =============================================================================
static void processFrameEvents() {
    // --- Thread-safety guard #1: strictly main-thread only -----------------
    // The command queue itself is mutex-protected (ThreadSafeQueue), but the
    // *effects* it feeds into (m_spawnedEnemies, engine actor calls) are not
    // — they must only ever run on the thread the game engine itself ticks
    // on. Refuse to dispatch if that invariant is ever violated instead of
    // silently racing with the render/physics thread.
    if (std::this_thread::get_id() != g_mainThreadId) {
        DUSK_LOG_ERROR("[HiveShock] CRITICAL: processFrameEvents() called off the main thread — dispatch skipped this call.");
        HIVESHOCK_TRACE("processFrameEvents: thread-safety violation detected (not main thread), aborting drain");
        return;
    }

    // --- Thread-safety guard #2: reentrancy -------------------------------
    // Guarantees dispatch never runs twice concurrently even if the hook and
    // mod_update() were ever both live for the same frame (see g_hookInstalled).
    bool expectedBusy = false;
    if (!g_dispatchBusy.compare_exchange_strong(expectedBusy, true, std::memory_order_acquire)) {
        HIVESHOCK_TRACE("processFrameEvents: re-entrant call skipped (dispatch already in progress)");
        return;
    }
    struct BusyGuard {
        ~BusyGuard() { g_dispatchBusy.store(false, std::memory_order_release); }
    } busyGuard;

    if (!g_effects) {
        return; // shutting down
    }
    g_frameEvents.clear();
    updateConnection();

    // Always ticked, also with the server switched off: the effects and
    // enemies that are already in the game still need looking after.
    g_effects->updateTimers();
    if (g_effects->takeDeath() && g_netBridge) {
        g_netBridge->sendEvent("{\"event\":\"player_death\",\"deaths\":" +
                               std::to_string(g_effects->stats().deaths) + "}");
    }

    if (g_netBridge) {
        g_netBridge->pollEvents(g_frameEvents);
    }
    for (auto& evt : g_frameEvents) {
        if (!hiveshock::EffectDispatcher::needsPlayableScene(evt.commandId)) {
            runCommand(evt);
        } else if (g_commands.size() < kMaxWaitingCommands) {
            g_commands.push_back(std::move(evt));
        } else {
            rejectCommand(evt, "too many commands waiting");
        }
    }

    const auto gap = std::chrono::milliseconds(hiveshock::settings().minGapMs);
    while (!g_commands.empty() && g_effects->canActNow()) {
        const auto now = std::chrono::steady_clock::now();
        if (now - g_lastEffectTime < gap) {
            break;
        }
        if (!runCommand(g_commands.front())) {
            break; // an earlier command of this frame took control from Link; try again later
        }
        g_lastEffectTime = now;
        g_commands.pop_front();
    }
}

static HookAction onFapGmExecutePre(
    [[maybe_unused]] ModContext* ctx,
    [[maybe_unused]] void*      args,
    [[maybe_unused]] void*      retval,
    [[maybe_unused]] void*      userdata)
{
    processFrameEvents();
    return HOOK_CONTINUE;
}

// =============================================================================
// Post-hook on dMeter2_c::_draw — see the MeterDraw hook comment above for
// why nametags are queued from here instead of onFapGmExecutePre.
// =============================================================================
static void onMeterDrawPost(
    [[maybe_unused]] ModContext* ctx,
    [[maybe_unused]] void*      args,
    [[maybe_unused]] void*      retval,
    [[maybe_unused]] void*      userdata)
{
    if (g_effects) {
        g_effects->submitNametags();
        g_effects->submitCounter();
    }
}

// =============================================================================
// Link weight hook callbacks (see the DEFINE_HOOKs above).
// =============================================================================
namespace {

/// Returns the active weight only when `link` is the player and a size effect is on.
const hiveshock::EffectDispatcher::LinkWeight* activeWeightFor(const daAlink_c* link) {
    if (!g_effects || link == nullptr || link != static_cast<void*>(dComIfGp_getPlayer(0))) {
        return nullptr;
    }
    const auto& w = g_effects->linkWeight();
    return w.active ? &w : nullptr;
}

// setNormalSpeedF is not recursive, so one saved value is enough.
float g_savedMaxSpeed = 0.0f;
bool  g_maxSpeedScaled = false;

} // namespace

static HookAction onLinkSpeedPre(
    [[maybe_unused]] ModContext* ctx, void* args, [[maybe_unused]] void* retval,
    [[maybe_unused]] void* userdata)
{
    auto* link = mods::arg<daAlink_c*>(args, 0);
    if (const auto* w = activeWeightFor(link)) {
        mods::arg_ref<float>(args, 1) *= w->accel; // i_speed (acceleration)
        mods::arg_ref<float>(args, 2) *= w->decel; // i_deceleration
        g_savedMaxSpeed  = link->mMaxSpeed;
        link->mMaxSpeed *= w->maxSpeed;
        g_maxSpeedScaled = true;
    }
    return HOOK_CONTINUE;
}

static void onLinkSpeedPost(
    [[maybe_unused]] ModContext* ctx, void* args, [[maybe_unused]] void* retval,
    [[maybe_unused]] void* userdata)
{
    if (g_maxSpeedScaled) {
        g_maxSpeedScaled = false;
        mods::arg<daAlink_c*>(args, 0)->mMaxSpeed = g_savedMaxSpeed;
    }
}

static void onLinkGravityPost(
    [[maybe_unused]] ModContext* ctx, void* args, [[maybe_unused]] void* retval,
    [[maybe_unused]] void* userdata)
{
    auto* link = mods::arg<daAlink_c*>(args, 0);
    const auto* w = activeWeightFor(link);
    // Leave water alone: there "gravity" is buoyancy and scaling it would sink or float Link.
    if (w == nullptr || link->checkModeFlg(daAlink_c::MODE_SWIMMING)) {
        return;
    }
    link->gravity      *= w->gravity;
    link->maxFallSpeed *= w->fall;
}

static void onLinkLandPost(
    [[maybe_unused]] ModContext* ctx, void* args, [[maybe_unused]] void* retval,
    [[maybe_unused]] void* userdata)
{
    if (activeWeightFor(mods::arg<daAlink_c*>(args, 0))) {
        g_effects->onLinkStepLand();
    }
}

// =============================================================================
// mod_initialize — Called once after the host loads the mod.
// =============================================================================
extern "C" {

MOD_EXPORT ModResult mod_initialize(ModError* out_error) {
    // ---- Banner ----
    DUSK_LOG_INFO("==============================================");
    DUSK_LOG_INFO("  HiveShock v%s — Interactive Stream Mod", kModVersion);
    DUSK_LOG_INFO("  Dusklight Engine v2.0.0");
    DUSK_LOG_INFO("==============================================");

    // ---- Record the main thread's identity for the dispatch guard ----
    // mod_initialize() is documented by the host SDK to run on the main
    // thread, so this is the one reliable place to capture it.
    g_mainThreadId = std::this_thread::get_id();

    // ---- Initialize crash handler & forensic logger ----
#ifndef _WIN32
    // Must happen before the first log is opened. On Windows the logs stay
    // next to the executable, as before.
    if (svc_host != nullptr) {
        const char* dataDir = nullptr;
        if (svc_host->data_dir(mod_ctx, &dataDir) == MOD_OK && dataDir != nullptr) {
            hiveshock::configureLogDirectory(dataDir);
        } else {
            DUSK_LOG_WARN("[HiveShock] No mod data folder from the host; logs go to the Dusklight user folder.");
        }
    }
#endif
    hiveshock::CrashHandler::instance().init();
    hiveshock::ForensicLog::instance(); // Force init of the forensic log file
    DUSK_LOG_INFO("[HiveShock] Crash handler installed, forensic logger active.");
    if (const char* p = hiveshock::ForensicLog::instance().path()) {
        DUSK_LOG_INFO("[HiveShock] Forensic log: %s", p);
    } else {
        DUSK_LOG_WARN("[HiveShock] Forensic log could not be opened; tracing disabled.");
    }
    if (const char* p = hiveshock::CrashHandler::instance().logPath()) {
        DUSK_LOG_INFO("[HiveShock] Crash log: %s", p);
    }
    HIVESHOCK_CHECKPOINT("mod_initialize::crash_handler_ready");

    // ---- Create effect dispatcher ----
    g_effects = std::make_unique<hiveshock::EffectDispatcher>();

    // ---- Options and menu ----
    // Neither is worth refusing to load for: without them the defaults apply.
    if (!hiveshock::initSettings()) {
        DUSK_LOG_WARN("[HiveShock] Some options could not be registered; their defaults are used.");
    }
    if (!hiveshock::initMenu()) {
        DUSK_LOG_WARN("[HiveShock] The menu could not be registered; the saved options still apply.");
    }

    // ---- Start TCP server ----
    updateConnection();
    DUSK_LOG_INFO("[HiveShock] Protocol: JSON lines or COMMAND_ID|SENDER|AMOUNT|PAYLOAD");

    // ---- Install main-loop hook ----
    // processFrameEvents() must run exactly once per frame, strictly on the
    // main thread. When the hook installs, it becomes the sole source of
    // that call; mod_update() then intentionally no-ops on this path (see
    // below) so the queue is never drained twice in the same frame.
    ModResult hookResult = mods::hook::add_pre<HiveShockTick>(onFapGmExecutePre);
    if (hookResult == MOD_OK) {
        g_hookInstalled.store(true, std::memory_order_release);
        DUSK_LOG_INFO("[HiveShock] Hook installed on fapGm_Execute — command dispatch driven by the hook.");
    } else {
        DUSK_LOG_WARN("[HiveShock] Hook on fapGm_Execute not installed; falling back to mod_update() for dispatch.");
    }

    // ---- Install donor-nametag hook (non-fatal if it fails) ----
    // Without this hook, everything else still works — spawns just won't
    // show a name above their head.
    ModResult meterHookResult = mods::hook::add_post<MeterDraw>(onMeterDrawPost);
    if (meterHookResult == MOD_OK) {
        DUSK_LOG_INFO("[HiveShock] Hook installed on dMeter2_c::_draw — donor nametags enabled.");
    } else {
        DUSK_LOG_WARN("[HiveShock] Hook on dMeter2_c::_draw not installed; donor nametags disabled.");
    }

    // ---- Install Link weight hooks (non-fatal: size effect still works, just without the feel) ----
    const bool weightHooksOk =
        mods::hook::add_pre<LinkSpeed>(onLinkSpeedPre) == MOD_OK &&
        mods::hook::add_post<LinkSpeed>(onLinkSpeedPost) == MOD_OK &&
        mods::hook::add_post<LinkGravity>(onLinkGravityPost) == MOD_OK &&
        mods::hook::add_post<LinkLand>(onLinkLandPost) == MOD_OK;
    if (weightHooksOk) {
        DUSK_LOG_INFO("[HiveShock] Link weight hooks installed — giant feels heavy, tiny feels light.");
    } else {
        DUSK_LOG_WARN("[HiveShock] Some Link weight hooks failed to install; size effect is visual only (or partial).");
    }

    DUSK_LOG_INFO("[HiveShock] Initialisation complete.");
    return MOD_OK;
}

// =============================================================================
// mod_update — Called every game tick on the main thread.
// =============================================================================
MOD_EXPORT ModResult mod_update([[maybe_unused]] ModError* out_error) {
    // Only act as a fallback dispatcher when the fapGm_Execute hook failed to
    // install. When the hook is live, it is the sole call site for
    // processFrameEvents() — calling it here too would double-drain the
    // queue every frame (harmless on its own since the queue empties on the
    // first call, but it's needless work and muddies the "strictly hooked"
    // guarantee this refactor is meant to establish).
    if (!g_hookInstalled.load(std::memory_order_acquire)) {
        processFrameEvents();
    }
    return MOD_OK;
}

// =============================================================================
// mod_shutdown — Called before the mod is unloaded.
//
// Tear-down order (reverse of initialisation):
//   1. Stop the TCP server and join the listener thread.
//   2. Destroy the effect dispatcher.
//   3. Clear any residual events.
//   (Hooks are automatically removed by the host when the mod is unloaded.)
// =============================================================================
MOD_EXPORT ModResult mod_shutdown([[maybe_unused]] ModError* out_error) {
    DUSK_LOG_INFO("[HiveShock] Shutting down...");

    // Explicitly uninstalled (mirrors tiktok_bridge) even though the host
    // also removes hooks automatically on unload — cheap and symmetric with
    // installation above.
    mods::hook::uninstall<MeterDraw>();
    mods::hook::uninstall<LinkSpeed>();
    mods::hook::uninstall<LinkGravity>();
    mods::hook::uninstall<LinkLand>();

    // Stop the network bridge first — this joins the listener thread.
    if (g_netBridge) {
        g_netBridge->stop();
        g_netBridge.reset();
    }

    g_effects.reset();
    g_frameEvents.clear();
    g_frameEvents.shrink_to_fit();
    g_commands.clear();

    // Last: put back the crash handler that was there before us, so nothing
    // points into this library once the host unloads it.
    hiveshock::CrashHandler::instance().shutdown();

    DUSK_LOG_INFO("[HiveShock] Shutdown complete. Goodbye!");
    return MOD_OK;
}

} // extern "C"
