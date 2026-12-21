// Checks armbat::DeferredReleases, the bound on how many references a guest
// deleted inside one native call the bridge keeps alive until that call
// returns. The bridge's other bookkeeping is modelled here by a table of live
// references: the property that matters is that a guest which creates and
// deletes a reference on every pass of a long loop never holds more than the
// bound, that every reference is released exactly once, and that the most
// recent deletions -- the ones a guest may still touch -- are the ones kept.
#include <stdio.h>

#include <cstdint>
#include <map>
#include <vector>

#include "armbat/deferred_releases.h"

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
    printf("  %s %s\n", condition ? "ok  " : "FAIL", what);
    failures += condition ? 0 : 1;
}

struct Pending {
    std::uint32_t handle = 0;
    std::uint32_t generation = 0;
};

// Stands in for the bridge's reference table: a handle is live until released,
// and a release of a handle that is not live is a double delete.
struct Table {
    std::map<std::uint32_t, std::uint32_t> live;  // handle -> generation
    std::uint32_t next = 1;
    std::size_t double_releases = 0;
    std::size_t high_water = 0;

    Pending Make() {
        const std::uint32_t handle = next++;
        live[handle] = handle * 7u;
        high_water = live.size() > high_water ? live.size() : high_water;
        return Pending{handle, handle * 7u};
    }

    void Release(const Pending& ref) {
        const auto found = live.find(ref.handle);
        if (found == live.end() || found->second != ref.generation) {
            ++double_releases;
            return;
        }
        live.erase(found);
    }

    // What the end of a native call does: release what is still on its frame,
    // skipping entries already released (the generation check in the bridge).
    void ReleaseFrame(const std::vector<Pending>& frame) {
        for (const Pending& ref : frame) {
            const auto found = live.find(ref.handle);
            if (found != live.end() && found->second == ref.generation) {
                live.erase(found);
            }
        }
    }
};

void LongCallStaysBounded() {
    printf("a long call that creates and deletes on every pass\n");
    constexpr std::size_t kLimit = 256;
    constexpr std::size_t kPasses = 120000;  // well past ART's 51200 globals
    Table table;
    armbat::DeferredReleases<Pending> deferred(kLimit);
    std::vector<Pending> frame;
    for (std::size_t pass = 0; pass < kPasses; ++pass) {
        const Pending made = table.Make();  // NewByteArray
        frame.push_back(made);
        // ... the guest uses it, then DeleteLocalRef:
        frame.push_back(made);
        deferred.Defer(made, [&table](const Pending& oldest) { table.Release(oldest); });
    }
    Check(table.high_water <= kLimit + 1, "live references never exceed the bound plus one");
    Check(table.live.size() == kLimit, "the most recent deletions are still alive");
    Check(deferred.Size() == kLimit, "the list holds exactly the bound");
    Check(table.live.count(table.next - 1) == 1, "the newest deletion is alive (delete, then return)");
    Check(table.live.count(table.next - kLimit) == 1, "the bound-th newest is alive");
    Check(table.live.count(table.next - kLimit - 1) == 0, "the one before it was released");
    table.ReleaseFrame(frame);
    deferred.Clear();
    Check(table.live.empty(), "the end of the call releases the rest");
    Check(table.double_releases == 0, "nothing was released twice");
}

// The behaviour before the bound: every deletion held to the end of the call.
// The table passes ART's limit, which is the abort this file exists for.
void UnboundedControlOverflows() {
    printf("control: without a bound the same loop passes ART's limit\n");
    constexpr std::size_t kArtGlobalLimit = 51200;
    Table table;
    armbat::DeferredReleases<Pending> deferred(static_cast<std::size_t>(-1));
    std::vector<Pending> frame;
    for (std::size_t pass = 0; pass < 60000; ++pass) {
        const Pending made = table.Make();
        frame.push_back(made);
        deferred.Defer(made, [&table](const Pending& oldest) { table.Release(oldest); });
    }
    Check(table.high_water > kArtGlobalLimit, "60000 deletions held at once");
    table.ReleaseFrame(frame);
    deferred.Clear();
    Check(table.live.empty() && table.double_releases == 0, "and all released at the end");
}

void ShortCallReleasesNothingEarly() {
    printf("a short call keeps every deletion until it returns\n");
    Table table;
    armbat::DeferredReleases<Pending> deferred(256);
    std::vector<Pending> frame;
    for (int pass = 0; pass < 10; ++pass) {
        const Pending made = table.Make();
        frame.push_back(made);
        deferred.Defer(made, [&table](const Pending& oldest) { table.Release(oldest); });
    }
    Check(table.live.size() == 10, "ten deletions, ten references still alive");
    table.ReleaseFrame(frame);
    deferred.Clear();
    Check(table.live.empty() && table.double_releases == 0, "released once, at the end");
}

void OrderIsOldestFirst() {
    printf("eviction order\n");
    armbat::DeferredReleases<int> deferred(3);
    std::vector<int> released;
    for (int value = 1; value <= 6; ++value) {
        deferred.Defer(value, [&released](int oldest) { released.push_back(oldest); });
    }
    Check(released == std::vector<int>({1, 2, 3}), "released 1, 2, 3 in order");
    Check(deferred.Size() == 3 && deferred.Limit() == 3, "4, 5, 6 still held");
    deferred.Clear();
    Check(deferred.Size() == 0, "Clear forgets without releasing");
    Check(released.size() == 3, "Clear released nothing");
}

void ZeroBoundReleasesAtOnce() {
    printf("a bound of zero is an immediate release\n");
    armbat::DeferredReleases<int> deferred(0);
    std::vector<int> released;
    deferred.Defer(9, [&released](int oldest) { released.push_back(oldest); });
    Check(released == std::vector<int>({9}) && deferred.Size() == 0, "released on the spot");
}

}  // namespace

int main() {
    LongCallStaysBounded();
    UnboundedControlOverflows();
    ShortCallReleasesNothingEarly();
    OrderIsOldestFirst();
    ZeroBoundReleasesAtOnce();
    printf(failures == 0 ? "ALL OK\n" : "%d FAILURES\n", failures);
    return failures == 0 ? 0 : 1;
}
