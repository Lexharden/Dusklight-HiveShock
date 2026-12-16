// =============================================================================
// HiveShock Mod for Dusklight v2.0.0
// effects.hpp — Effect dispatch system (header)
//
// Translates inbound CommandEvents into in-game actions: spawning entities,
// modifying player stats, transforming Link, and managing game state.
// All public methods run exclusively on the main game thread.
//
// Copyright (c) 2026 HiveShock Contributors — MIT License
// =============================================================================
#pragma once

#include "admission.hpp"   // enemy limits
#include "net_bridge.hpp"  // CommandEvent
#include "settings.hpp"    // Category

#include "global.h"        // s16, u16, etc.
#include "SSystem/SComponent/c_xyz.h" // cXyz
#include "f_pc/f_pc_manager.h" // fpc_ProcID
#include "d/d_drawlist.h"   // dDlst_base_c — donor-nametag drawlist (also forward-declares JUTFont)

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include <cstring>

class fopAc_ac_c;

namespace hiveshock {

struct SpawnEntry;

// =============================================================================
// NameTagDrawlist — draws each tracked spawn's donor name above its head.
//
// Ported from tiktok_bridge (dusklight_1.4.1). draw() is implemented
// out-of-line in effects.cpp (it needs the full JUTFont.h, which we don't
// want to drag into every TU that includes this header — d_drawlist.h above
// only forward-declares JUTFont, which is enough here).
//
// Populated by EffectDispatcher::submitNametags(), which must be called from
// a post-hook on dMeter2_c::_draw (see mod.cpp), NOT from the regular
// per-frame command-dispatch hook — the 2D drawlist is reset every frame,
// and meter-draw runs right after that reset, which is the only point where
// entries queued here actually survive to the frame's Painter pass.
// =============================================================================
class NameTagDrawlist : public dDlst_base_c {
public:
    static constexpr int kMaxEntries = 128; // one per tracked spawn; extra ones go untagged

    struct Entry {
        char  text[24]{};
        float x = 0.0f;
        float y = 0.0f;
    };

    Entry entries[kMaxEntries]{};
    int   count = 0;

    void draw() override;
};

/// Small on-screen line with the viewers' enemies (option "counter"). Queued
/// from the same hook as the nametags, for the same reason.
class CounterDrawlist : public dDlst_base_c {
public:
    char text[96]{};
    void draw() override;
};

/// Numbers shown in the menu and in the on-screen counter.
struct SpawnStats {
    uint32_t total{0};    // enemies received
    uint32_t spawned{0};  // of those, how many entered the game
    uint32_t defeated{0}; // killed, cleared or left behind
    uint32_t failed{0};   // could not be created after several tries
    uint32_t deaths{0};   // Link's
    admission::Field   field{};
    size_t             waiting{0};
    admission::Verdict blockedBy{admission::Verdict::Admit};
    bool               gameBusy{false}; // paused, loading, cutscene...: nothing can enter
};

struct EffectResult {
    bool success{false};
    char message[256]{};

    /// Set by EffectDispatcher::dispatch() itself (not by handlers) when the
    /// command was rejected purely because the scene wasn't ready / the
    /// player couldn't act yet — e.g. sent mid-door-transition. Distinct from
    /// a genuine failure (unknown command, actor cap, etc.): the caller
    /// (mod.cpp) should requeue and retry a deferred command on a later
    /// frame instead of dropping it. Without this, a command that happens to
    /// land during a transition is silently lost forever, even though the
    /// transition clears itself a moment later.
    bool deferred{false};

    EffectResult() = default;
    EffectResult(bool s, const char* msg) : success(s) {
        if (msg != nullptr) {
            std::strncpy(message, msg, sizeof(message) - 1);
            message[sizeof(message) - 1] = '\0';
        }
    }
    EffectResult(bool s, const std::string& msg) : EffectResult(s, msg.c_str()) {}
};

class EffectDispatcher {
public:
    EffectDispatcher();
    ~EffectDispatcher(); // puts Link's model back to normal size if a size effect is active

    /// Dispatch a single command event on the main thread.
    EffectResult dispatch(const CommandEvent& event);

    /// False for commands that only touch the mod's own queue (enemies,
    /// armies...) or must always go through: dispatch them at any time. The
    /// others have to wait for canActNow().
    static bool needsPlayableScene(const std::string& commandId);

    /// Cheap check, safe every frame: Link is in control and the scene is settled.
    bool canActNow() const;

    /// Removes the live enemies and animals. The queue carries on.
    size_t clearEnemies();
    /// Forgets the enemies still waiting.
    size_t clearQueue();

    const SpawnStats& stats() const { return m_stats; }
    void resetStats();

    /// True once each time Link dies.
    bool takeDeath();

    /// Spawns an actor near the player. `senderName` (the viewer/donor who
    /// triggered it) is tracked alongside the actor so its nametag can be
    /// drawn above its head — see submitNametags().
    EffectResult spawnActor(const SpawnEntry& entry, uint32_t customParams = 0, float customOffsetY = 0.0f,
                             const std::string& senderName = {});

    /// Per-frame bookkeeping for active timed effects.
    void updateTimers();

    /// Queues the on-screen counter, if enabled. Same hook as submitNametags().
    void submitCounter();

    /// Draws the donor-name tag above every currently tracked, alive spawn.
    /// Call this from a post-hook on dMeter2_c::_draw (see mod.cpp) — see the
    /// NameTagDrawlist comment for why it can't run from the usual per-frame
    /// command-dispatch hook.
    void submitNametags();

private:
    // --- Handlers: Spawns & Armies ---
    EffectResult handleSpawnEntity(const CommandEvent& event);
    EffectResult handleRandomEnemy(const CommandEvent& event);
    EffectResult handleArmy(const CommandEvent& event);
    EffectResult handleBeeSwarm(const CommandEvent& event);
    EffectResult handleClearEnemies(const CommandEvent& event);
    EffectResult handleClearQueue(const CommandEvent& event);
    EffectResult handleStatus(const CommandEvent& event);
    EffectResult handleGreatFairy(const CommandEvent& event);

    // --- Handlers: Player Stats & Combat ---
    EffectResult handleHeal(const CommandEvent& event);
    EffectResult handleDamage(const CommandEvent& event);
    EffectResult handleKill(const CommandEvent& event);
    EffectResult handleRupees(const CommandEvent& event);
    EffectResult handleStealRupees(const CommandEvent& event);
    EffectResult handleFillRupees(const CommandEvent& event);
    EffectResult handleEmptyOil(const CommandEvent& event);
    EffectResult handleFillOil(const CommandEvent& event);
    EffectResult handleKnockback(const CommandEvent& event);
    EffectResult handleExplode(const CommandEvent& event);

    // --- Handlers: Transformation & Equipment ---
    EffectResult handleWolfToggle(const CommandEvent& event);
    EffectResult handleForceWolf(const CommandEvent& event);
    EffectResult handleForceHuman(const CommandEvent& event);
    EffectResult handleIronBootsToggle(const CommandEvent& event);
    EffectResult handleIronBootsOn(const CommandEvent& event);
    EffectResult handleIronBootsOff(const CommandEvent& event);
    EffectResult handleSummonEpona(const CommandEvent& event);
    EffectResult handleDismountHorse(const CommandEvent& event);
    EffectResult handleLinkTiny(const CommandEvent& event);
    EffectResult handleLinkGiant(const CommandEvent& event);
    EffectResult handleLinkSizeReset(const CommandEvent& event);

    // --- Link size effect (tiny / giant) ---
    // daAlink_c never reads fopAc_ac_c::scale for its own model: setMatrix()
    // builds the base matrix from translation + rotation only. The supported
    // way to resize him is J3DModel::setBaseScale() on mpLinkModel (the engine
    // itself uses it for the held-item and lantern-glow models). Every joint
    // matrix derives from that base, so the sword/shield/hat that follow his
    // joints move with it. Collision radius and camera are NOT scaled.
    //
    // The scale is re-applied every frame (cheap) because mpLinkModel is
    // replaced on wolf <-> human changes and on scene re-creation, which would
    // otherwise silently drop the effect.
    void  startLinkScale(float target, uint32_t seconds);
    void  tickLinkScale();
    void  applyLinkScale(float scale) const;

    static constexpr float    kLinkTinyScale      = 0.35f;
    static constexpr float    kLinkGiantScale     = 2.5f;
    static constexpr float    kLinkScaleStepPerFrame = 0.03f; // smooth grow/shrink, ~0.7-1.7 s
    static constexpr uint32_t kLinkScaleDefaultSec = 30;
    static constexpr uint32_t kLinkScaleMaxSec     = 300;

public:
    /// Physics multipliers that go with Link's current size, so a giant FEELS
    /// heavy and a tiny one light instead of just looking different. Derived
    /// from the live m_linkScale (so they ease in/out with the model) as
    /// scale^exponent. Consumed by the daAlink_c hooks in mod.cpp
    /// (setNormalSpeedF / setSpecialGravity / setStepLandVibration):
    ///   giant: slow to start and to stop (inertia), a bit slower top speed,
    ///          stronger gravity and faster fall (lower, heavier jumps),
    ///          a ground shake on every landing.
    ///   tiny:  snappy start/stop, slightly faster top speed, weak gravity
    ///          and slow fall (floaty, higher jumps).
    struct LinkWeight {
        bool  active{false};
        float accel{1.0f};    // walk/run acceleration per frame
        float decel{1.0f};    // braking per frame
        float maxSpeed{1.0f}; // top walk/run speed
        float gravity{1.0f};
        float fall{1.0f};     // terminal fall speed
    };
    const LinkWeight& linkWeight() const { return m_linkWeight; }

    /// Called from a post-hook on daAlink_c::setStepLandVibration: adds a
    /// heavy ground shake when a giant Link lands.
    void onLinkStepLand() const;

private:
    LinkWeight m_linkWeight;
    void updateLinkWeight();

    float    m_linkScale{1.0f};         // scale currently applied to the model
    float    m_linkScaleTarget{1.0f};   // where m_linkScale is heading
    uint32_t m_linkScaleFramesLeft{0};  // frames until the effect ends and target returns to 1.0

    // --- Handlers: Game State & Save ---
    EffectResult handleReset(const CommandEvent& event);
    EffectResult handleDeleteSave(const CommandEvent& event);

    // --- Utility helpers ---
    bool validateSpawnConditions() const;
    cXyz getSpawnPosition(float offsetY = 0.0f) const;

    /// Sets a freshly spawned actor's initial action state to immediately
    /// chase/attack Link instead of its default idle/wait behaviour, per
    /// actor type. Ported from tiktok_bridge's ForceAggro(). No-op (actor
    /// just faces Link) for any procName not covered — safer than guessing.
    /// Must only be called once the actor has finished its create() phase —
    /// see tickTrackedSpawns().
    void forceAggro(fopAc_ac_c* actor) const;

    /// Per-frame pass over m_spawnedEnemies: applies forceAggro() once each
    /// actor finishes creating, keeps Puppet Zelda tame, and prunes actors
    /// that died/despawned. Runs from updateTimers(), i.e. before the
    /// engine's own actor execute for the frame.
    void tickTrackedSpawns();

    /// Deletes a tracked spawn. A Gibdo mid-scream is first told to finish it
    /// (mCryTimer = 1) and deleted a few frames later: its file-static m_cry_gi
    /// is only cleared by its own execute, and a dangling one stops every later
    /// Gibdo from attacking. (Replaces the old engine-side fix in _delete().)
    void safeDelete(fpc_ProcID id);
    struct DyingGibdo { fpc_ProcID id; u8 framesLeft; };
    std::vector<DyingGibdo> m_dyingGibdos;
    void tickDyingGibdos();

    /// Logs free heap sizes (diagnostics for silent create() failures).
    void logHeapState(const char* tag) const;

    /// Everything that happens when Link moves to another room or scene.
    void onZoneChange(bool sceneReloaded);

    /// Puts a tracked enemy that was lost (not defeated) back in the queue.
    struct TrackedSpawn;
    void requeue(const TrackedSpawn& tracked, uint32_t attempts);

    /// True once every Leever of a group is dead; its parent never dies alone.
    static bool leeverGroupDefeated(fopAc_ac_c* actor);

    void tickDeath();

    /// Keeps Puppet Zelda from running her Palace-of-Twilight boss script:
    /// undoes create()'s one-shot save/message side effects, keeps her
    /// health from ever reaching 0 (which is what starts the defeat
    /// cutscene + dStage_changeScene), and kills her like a normal enemy on
    /// the third hit. Returns true if she was killed this frame.
    bool tamePuppetZelda(TrackedSpawn& tracked, fopAc_ac_c* actor);

    // --- Extended scene-safety gating ---
    // Ported from tiktok_bridge (dusklight_1.4.1), a previous mod that spawned
    // actors reliably over long sessions. validateSpawnConditions() above only
    // checked "is there a player and a stage" — this adds the checks that mod
    // actually needed to avoid corrupting engine state: no spawns during pause,
    // cutscenes, scene transitions, game-over, or in the ~1.6s right after a
    // scene becomes current (systems like the room/layer manager are still
    // settling then). isSceneReady() tracks that settle time via
    // m_stableFrames, ticked once per frame from updateTimers().
    bool isPlaySceneAlive() const;
    bool isHardTransition() const;
    bool isLinkProcUnsafe() const;
    bool isPlayerUnableToFight() const;
    bool isSceneReady() const;
    void tickSceneSafety();

    /// Writes a short description of whichever specific condition is
    /// currently making isPlayerUnableToFight()/isHardTransition() block
    /// effects into `out` (empty string if nothing is blocking). Exists only
    /// for tickSceneSafety()'s stuck-state diagnostic logging — duplicates
    /// the same checks as isHardTransition()/isLinkProcUnsafe() read-only,
    /// no behavior change, just visibility into WHY when it's stuck.
    void describeBlockReason(char* out, size_t outSize) const;

    /// The game logic always runs at 30 ticks per second (dusk::game_clock::kSimPeriod),
    /// whatever the display frame rate. Every "frame" counter in this class is a tick.
    static constexpr uint32_t kTicksPerSecond = 30;
    static constexpr uint32_t kMinStableFrames = 48; // ~1.6 s before spawns unlock
    uint32_t m_stableFrames{0};
    uint32_t m_frameCounter{0}; // ticked once per updateTimers(); diagnostics only
    char     m_lastLoggedBlockReason[80]{}; // change-detection only, for the trace log
    bool     m_wasInHardTransition{false};

    // --- Enemy queue ---
    // Every enemy and animal goes through here and enters when admission.hpp
    // lets it. At most one per frame even with the limits off: crashes were
    // only ever seen after a burst of several *identical* actors created
    // within the same frame (bokoblin_army/goat_army), never after a lone
    // spawn (hiveshock_forensic.log).
    // The queue survives room and scene changes; when it is full the newest
    // command is rejected, never an older one.
    struct PendingSpawn {
        const SpawnEntry* entry; // always an entry of getSpawnTable()
        std::string       senderName;
        uint32_t          notBefore{0}; // m_frameCounter, while waiting to retry
        uint32_t          attempts{0};
        bool              returning{false}; // was already counted as spawned
    };
    std::deque<PendingSpawn> m_pendingSpawns;
    uint32_t                 m_nextSpawnFrame{0};

    EffectResult queueSpawns(const SpawnEntry& entry, uint32_t count, const std::string& senderName);
    void tickSpawnQueue();
    admission::Field measureField() const;

    static constexpr size_t   kMaxPendingSpawns  = 1000;
    static constexpr uint32_t kMaxArmySize       = 100;
    static constexpr uint32_t kSpawnGapFrames    = 8;   // with the limits on, so a refill is not a burst
    static constexpr uint32_t kRetryFrames       = 30;
    static constexpr uint32_t kMaxSpawnAttempts  = 4;
    static constexpr size_t   kMaxTrackedOthers  = 64;  // animals and items; the oldest is recycled
    static constexpr float    kNearbyRadius      = 5000.0f;
    static constexpr float    kLostDistance      = 4000.0f;
    static constexpr uint32_t kLostFrames        = 600; // 20 s that far away: bring it back next to Link
    static constexpr uint32_t kRoomGraceFrames   = 90;  // after a room change, vanishing is not dying

    // --- Tracked state ---
    struct TrackedSpawn {
        fpc_ProcID  id;
        std::string donor; // truncated/sanitized viewer name, or empty for non-donor spawns
        s16         procName{0};
        bool        aggroApplied{false};
        u32         creatingFrames{0}; // frames spent in fpcM_IsCreating; stuck creates get culled
        u32         spawnFrame{0};     // m_frameCounter when fopAcM_create() returned (diagnostics)
        const SpawnEntry* entry{nullptr}; // entry of getSpawnTable(), or the static Epona entry
        uint32_t    attempts{0};     // create() failures so far
        s16         lastHealth{0};
        uint32_t    lostFrames{0};   // consecutive frames too far from Link
        bool        existedOnce{false}; // true once create() finished and the actor was found; false at removal = create() failed

        // Puppet Zelda only — see tamePuppetZelda().
        bool        zeldaInit{false};
        bool        zeldaDunSwitch2WasSet{false}; // dungeon switch 2 state before her create() set it
        u8          zeldaHits{0};
    };
    static bool isEnemy(const TrackedSpawn& tracked);
    static std::string truncateDonorName(const std::string& user);

    std::vector<TrackedSpawn> m_spawnedEnemies;
    char                      m_trackedStage[8]{}; // stage/room the tracked spawns belong to
    int                       m_trackedRoom{-1};
    fpc_ProcID                m_trackedScene{static_cast<fpc_ProcID>(0xFFFFFFFF)}; // play scene process
    uint32_t                  m_roomGraceUntil{0};
    SpawnStats                m_stats;
    bool                      m_wasGameOver{false};
    bool                      m_deathEvent{false};   // for takeDeath()
    bool                      m_deathPending{false}; // Link died; live enemies not handled yet
    CounterDrawlist           m_counterDraw;
    NameTagDrawlist          m_nameTagDraw;
    bool                      m_puppetZeldaBgmActive{false}; // her create() started boss BGM; restore scene BGM once none are left

    // --- Dispatch table ---
    using HandlerFn = EffectResult (EffectDispatcher::*)(const CommandEvent&);
    struct CommandInfo {
        HandlerFn handler;
        Category  category;
        bool      anytime{false}; // see needsPlayableScene()
    };
    static const std::unordered_map<std::string, CommandInfo>& getDispatchTable();
};

} // namespace hiveshock
