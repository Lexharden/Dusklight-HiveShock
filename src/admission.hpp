// =============================================================================
// HiveShock Mod for Dusklight v2.0.0
// admission.hpp — Which waiting enemy may enter the game, and when
//
// Same rules as the other HiveShock games (HiveShockAdmission.h in Ship of
// Harkinian / 2 Ship). No engine types here, so it can be tested on its own
// (tests/admission_test.cpp).
//
// Every enemy has a weight. Ordinary enemies share a pool of `maxLoad` points.
// Elite enemies (weight >= kEliteWeight) have `eliteReserve` points of their
// own on top, and overflow into the pool when those are used up. While an
// elite waits, the room that frees up is kept for it.
//
// Nothing here ever removes an enemy: one that does not fit waits its turn.
//
// Copyright (c) 2026 HiveShock Contributors — MIT License
// =============================================================================
#pragma once

#include <algorithm>
#include <cstddef>

namespace hiveshock::admission {

inline constexpr int kEliteWeight = 3;

/// Applied even with the limits off: the engine has 256 body-collider slots
/// (cCcS::mpObjCo) shared with the scene, and silently drops what is over.
inline constexpr int kSafetyCap = 128;

struct Limits {
    bool enabled{true};
    int  maxLoad{14};
    int  eliteReserve{10};
    bool elitePriority{true};
    int  maxAlive{32};
    int  maxNearby{40};
};

/// What is in the game right now.
struct Field {
    int ordinaryLoad{0}; // weight of our ordinary enemies
    int eliteLoad{0};    // weight of our elite enemies
    int alive{0};        // our enemies, by head
    int nearby{0};       // every enemy around Link, the game's own included
};

enum class Verdict { Admit, LoadFull, EliteFull, TooManyAlive, TooManyNearby, SafetyCap };

constexpr const char* describe(Verdict v) {
    switch (v) {
    case Verdict::Admit:         return "";
    case Verdict::LoadFull:      return "enemy load is at its limit";
    case Verdict::EliteFull:     return "an elite enemy is waiting for room";
    case Verdict::TooManyAlive:  return "too many viewer enemies alive";
    case Verdict::TooManyNearby: return "too many enemies around Link";
    case Verdict::SafetyCap:     return "engine safety cap reached";
    }
    return "";
}

constexpr bool isElite(int weight) { return weight >= kEliteWeight; }

constexpr Verdict check(int weight, const Field& f, const Limits& l) {
    if (f.alive >= kSafetyCap) {
        return Verdict::SafetyCap;
    }
    // One enemy is always allowed, whatever its weight and however crowded the
    // area is: otherwise the queue could be stuck for good.
    if (!l.enabled || f.alive == 0) {
        return Verdict::Admit;
    }

    const bool elite = isElite(weight);
    // Ordinary enemies leave a few heads free for the elite reserve.
    const int kept = (elite || l.eliteReserve <= 0) ? 0 : (l.eliteReserve + kEliteWeight - 1) / kEliteWeight;
    if (f.alive >= std::max(1, l.maxAlive - kept)) {
        return Verdict::TooManyAlive;
    }
    if (f.nearby >= std::max(1, l.maxNearby - kept)) {
        return Verdict::TooManyNearby;
    }

    const int eliteAfter = f.eliteLoad + (elite ? weight : 0);
    if (elite && eliteAfter <= l.eliteReserve) {
        return Verdict::Admit;
    }
    const int poolAfter = f.ordinaryLoad + (elite ? 0 : weight) + std::max(0, eliteAfter - l.eliteReserve);
    if (poolAfter <= l.maxLoad) {
        return Verdict::Admit;
    }
    return elite ? Verdict::EliteFull : Verdict::LoadFull;
}

inline constexpr size_t kNone = static_cast<size_t>(-1);

struct Pick {
    size_t  index{kNone};
    Verdict blockedBy{Verdict::Admit}; // why nobody entered, when index == kNone
};

/// Picks the next entry of a FIFO queue. `weightAt(i)` is its weight and
/// `readyAt(i)` is false while an entry is waiting to be retried.
template <typename WeightAt, typename ReadyAt>
Pick pickNext(size_t count, WeightAt&& weightAt, ReadyAt&& readyAt, const Field& field, const Limits& limits) {
    Pick pick;
    const bool elitesFirst = limits.enabled && limits.elitePriority;
    // Pass 0: elites only. Pass 1: the rest (everyone when there is no priority).
    for (int pass = elitesFirst ? 0 : 1; pass < 2; ++pass) {
        bool blocked[2] = {false, false}; // a full lane keeps its first entry's turn
        for (size_t i = 0; i < count; ++i) {
            const int  weight = weightAt(i);
            const bool elite  = isElite(weight);
            if ((elitesFirst && elite != (pass == 0)) || blocked[elite] || !readyAt(i)) {
                continue;
            }
            const Verdict v = check(weight, field, limits);
            if (v == Verdict::Admit) {
                return {i, Verdict::Admit};
            }
            blocked[elite] = true;
            if (pick.blockedBy == Verdict::Admit) {
                pick.blockedBy = v;
            }
            if (blocked[0] && blocked[1]) {
                break;
            }
        }
        if (pass == 0 && blocked[1]) {
            break; // the freed room belongs to the waiting elite
        }
    }
    return pick;
}

} // namespace hiveshock::admission
