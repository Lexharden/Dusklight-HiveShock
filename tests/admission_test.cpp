// Checks the enemy limits without the game (see src/admission.hpp).
#include "../src/admission.hpp"

#include <cstdio>
#include <vector>

using namespace hiveshock::admission;

static int g_failures = 0;
#define CHECK(cond) \
    do { if (!(cond)) { std::printf("FAILED line %d: %s\n", __LINE__, #cond); ++g_failures; } } while (0)

static Pick pick(const std::vector<int>& queue, const Field& f, const Limits& l, size_t notReady = kNone) {
    return pickNext(queue.size(), [&](size_t i) { return queue[i]; }, [&](size_t i) { return i != notReady; }, f, l);
}

int main() {
    const Limits def;

    // Load: ordinary enemies share 14 points.
    CHECK(check(2, Field{12, 0, 6, 6}, def) == Verdict::Admit);
    CHECK(check(2, Field{13, 0, 7, 7}, def) == Verdict::LoadFull);
    // Elites use their own 10 points first, then whatever the pool has left.
    CHECK(check(4, Field{14, 4, 8, 8}, def) == Verdict::Admit);
    CHECK(check(4, Field{14, 8, 9, 9}, def) == Verdict::EliteFull);
    CHECK(check(4, Field{12, 8, 8, 8}, def) == Verdict::Admit);
    CHECK(check(2, Field{12, 12, 8, 8}, def) == Verdict::LoadFull); // elite overflow counts in the pool
    // Heads: ordinary enemies leave 4 of 32 free for elites.
    Limits roomy = def;
    roomy.maxLoad = 100;
    CHECK(check(1, Field{28, 0, 28, 28}, roomy) == Verdict::TooManyAlive);
    CHECK(check(3, Field{28, 0, 28, 28}, roomy) == Verdict::Admit);
    CHECK(check(1, Field{5, 0, 5, 36}, roomy) == Verdict::TooManyNearby);
    // Never stuck: the first one always enters.
    CHECK(check(40, Field{0, 0, 0, 500}, def) == Verdict::Admit);

    // Limits off: anything goes, up to the engine cap.
    Limits off = def;
    off.enabled = false;
    CHECK(check(6, Field{90, 30, 127, 300}, off) == Verdict::Admit);
    CHECK(check(1, Field{0, 0, kSafetyCap, 0}, off) == Verdict::SafetyCap);
    CHECK(pick({1, 6, 1}, Field{90, 30, 100, 300}, off).index == 0); // plain order, no elite priority

    // Queue order.
    CHECK(pick({}, Field{}, def).index == kNone);
    CHECK(pick({1, 1, 3}, Field{2, 0, 1, 1}, def).index == 2);   // elites first
    Limits fifo = def;
    fifo.elitePriority = false;
    CHECK(pick({1, 1, 3}, Field{2, 0, 1, 1}, fifo).index == 0);
    // A waiting elite keeps the freed room for itself...
    Pick p = pick({1, 4}, Field{13, 8, 9, 9}, def);
    CHECK(p.index == kNone && p.blockedBy == Verdict::EliteFull);
    // ...but not while it is only waiting for a retry.
    CHECK(pick({1, 4}, Field{13, 8, 9, 9}, def, 1).index == 0);
    // A big ordinary enemy at the front is not overtaken by a small one.
    p = pick({2, 1}, Field{13, 0, 9, 9}, def);
    CHECK(p.index == kNone && p.blockedBy == Verdict::LoadFull);

    std::printf(g_failures == 0 ? "All admission tests passed\n" : "%d failure(s)\n", g_failures);
    return g_failures != 0;
}
