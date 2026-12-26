#include "armbat/selftest.h"

#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <thread>

#include "armbat/detail/report.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_memory.h"

namespace armbat {
namespace {

constexpr std::uint32_t kPage = 0x1000;
constexpr std::uint32_t kMirrorBase = GuestArena::kMirrorBase;
constexpr std::uint32_t kMirrorEnd = GuestArena::kMirrorEnd;
constexpr std::uint64_t kMirrorSize =
    static_cast<std::uint64_t>(kMirrorEnd) - kMirrorBase;

constexpr int kMapPrivate = 0x02;
constexpr int kMapFixed = 0x10;
constexpr int kMapAnonymous = 0x20;
constexpr int kMapFixedNoReplace = 0x100000;

SuiteReport RunGuestArenaSelftestImpl() {
    detail::Reporter report;
    GuestArena arena(GuestArena::kDefaultSize);
    report.Check("arena constructed", arena.Ok(), arena.Error() ? arena.Error() : "no error");
    if (!arena.Ok()) {
        return SuiteReport{report.Text("armbat GuestArena reservation\n"), report.Failures()};
    }

    auto ByteAt = [&](std::uint32_t addr, std::uint32_t offset) -> unsigned char* {
        return reinterpret_cast<unsigned char*>(arena.Ptr(addr)) + offset;
    };

    // Reservation covers the whole mirror range before any guest mapping exists.
    report.Check("reserve mirror range", arena.Reserve(kMirrorBase, kMirrorSize),
                 "Reserve should accept the full mirror range");
    report.Check("reserve mirror range twice rejected", !arena.Reserve(kMirrorBase, kMirrorSize),
                 "overlapping reservation must fail");
    report.Check("reserve zero length rejected", !arena.Reserve(kMirrorBase, 0),
                 "zero length reservation must fail");
    report.Check("reserve past arena rejected", !arena.Reserve(kMirrorEnd, kMirrorSize),
                 "reservation past the arena must fail");
    report.Check("reserve partial mirror overlap rejected",
                 !arena.Reserve(kMirrorBase - kPage, kPage * 2),
                 "reservation overlapping mirror range must fail");
    report.Check("reserve crossing mirror end rejected",
                 !arena.Reserve(kMirrorEnd - kPage, kPage * 2),
                 "reservation crossing mirror end must fail");

    // Uncommitted reserved pages are occupied for foreign checks but not mapped pages.
    const std::uint32_t mirror_mid = kMirrorBase + 0x8000000u;
    report.Check("uncommitted mirror AnyMapped at base", arena.AnyMapped(kMirrorBase, kPage),
                 "reserved pages must count as occupied");
    report.Check("uncommitted mirror AnyMapped at middle",
                 arena.AnyMapped(mirror_mid, kPage), "middle reserved page must count as occupied");
    report.Check("uncommitted mirror AnyMapped at last page",
                 arena.AnyMapped(kMirrorEnd - kPage, kPage),
                 "last reserved page must count as occupied");
    report.Check("reserved range does not mark outside", !arena.AnyMapped(kMirrorEnd, kPage),
                 "page after mirror range must be free");
    report.Check("uncommitted reserved page not IsMapped", !arena.IsMapped(kMirrorBase),
                 "reserved page is not committed yet");
    report.Check("uncommitted reserved page not IsCommitted",
                 !arena.IsCommitted(kMirrorBase, kPage), "reserved page is not committed yet");
    report.Check("uncommitted reserved page MappedEnd zero", arena.MappedEnd(kMirrorBase) == 0,
                 "uncommitted reserved range has no mapped end");

    // Normal mappings and MapReserved must respect the reserved range at every boundary.
    report.Check("Map at mirror base rejected", !arena.Map(kMirrorBase, kPage),
                 "normal Map must not enter reserved range");
    report.Check("Map inside mirror rejected", !arena.Map(kMirrorBase + 0x10000, kPage * 4),
                 "normal Map must not enter reserved range");
    report.Check("Map crossing into mirror rejected", !arena.Map(kMirrorBase - kPage, kPage * 2),
                 "normal Map must not cross into reserved range");
    report.Check("Map crossing out of mirror rejected",
                 !arena.Map(kMirrorEnd - kPage, kPage * 2),
                 "normal Map must not cross out of reserved range");
    report.Check("rejected crossing Map leaves page unmapped", !arena.IsMapped(kMirrorBase - kPage),
                 "rejected mapping must not map any page");
    report.Check("MapReserved outside rejected", !arena.MapReserved(kMirrorBase - kPage, kPage),
                 "MapReserved must require a registered reservation");
    report.Check("MapReserved after mirror end rejected", !arena.MapReserved(kMirrorEnd, kPage),
                 "MapReserved must not cross the mirror end");
    report.Check("MapReserved crossing mirror end rejected",
                 !arena.MapReserved(kMirrorEnd - kPage, kPage * 2),
                 "MapReserved must stay inside the reserved range");
    report.Check("Protect uncommitted reserved rejected", !arena.Protect(kMirrorBase, kPage, 0),
                 "Protect must not touch reserved pages");
    report.Check("Unmap uncommitted reserved rejected", !arena.Unmap(kMirrorBase, kPage),
                 "Unmap must not touch reserved pages");

    // MapReserved commits only inside the reservation and keeps the block writable.
    const std::uint32_t mirror_first = kMirrorBase;
    const std::uint32_t mirror_slot = kMirrorBase + 0x10000;
    const std::uint32_t mirror_slot_size = 0x10000;
    const std::uint32_t mirror_last = kMirrorEnd - kPage;
    report.Check("MapReserved first mirror page", arena.MapReserved(mirror_first, kPage),
                 "first page of reserved range should map");
    report.Check("MapReserved mirror slot", arena.MapReserved(mirror_slot, mirror_slot_size),
                 "interior reserved block should map");
    report.Check("MapReserved last mirror page", arena.MapReserved(mirror_last, kPage),
                 "last page of reserved range should map");
    report.Check("mapped mirror page IsMapped", arena.IsMapped(mirror_slot),
                 "MapReserved must commit pages");
    report.Check("mapped mirror page IsCommitted",
                 arena.IsCommitted(mirror_slot, mirror_slot_size), "mirror block must be committed");
    report.Check("mapped mirror page IsWritable", arena.IsWritable(mirror_slot, mirror_slot_size),
                 "mirror block must be writable");
    ByteAt(mirror_first, 0)[0] = 0xA1;
    ByteAt(mirror_slot, 0)[0] = 0xB2;
    ByteAt(mirror_slot, mirror_slot_size - 1)[0] = 0xC3;
    ByteAt(mirror_last, 0)[0] = 0xD4;
    report.Check("mirror block writes visible",
                 ByteAt(mirror_first, 0)[0] == 0xA1 && ByteAt(mirror_slot, 0)[0] == 0xB2 &&
                     ByteAt(mirror_slot, mirror_slot_size - 1)[0] == 0xC3 &&
                     ByteAt(mirror_last, 0)[0] == 0xD4,
                 "writes to mapped mirror pages must succeed");
    report.Check("MapReserved repeated on mapped page rejected",
                 !arena.MapReserved(mirror_first, kPage), "already mapped pages may not remap");
    report.Check("MapReserved overlapping mapped page rejected",
                 !arena.MapReserved(mirror_slot + mirror_slot_size - kPage, kPage * 2),
                 "MapReserved must reject overlapping mapped pages");

    // Protect and Unmap never alter reserved pages, mapped or not.
    report.Check("Protect mapped mirror rejected", !arena.Protect(mirror_slot, kPage, 0),
                 "Protect must reject reserved mirror pages");
    report.Check("Protect partial mirror overlap rejected",
                 !arena.Protect(mirror_slot - kPage, kPage * 2, 0),
                 "Protect must reject partial reserved overlaps");
    report.Check("Unmap mapped mirror rejected", !arena.Unmap(mirror_slot, mirror_slot_size),
                 "Unmap must reject reserved mirror pages");
    report.Check("Unmap partial mirror overlap rejected",
                 !arena.Unmap(mirror_slot - kPage, kPage * 2),
                 "Unmap must reject partial reserved overlaps");
    report.Check("mirror data survives Protect and Unmap",
                 ByteAt(mirror_slot, 0)[0] == 0xB2 &&
                     ByteAt(mirror_slot, mirror_slot_size - 1)[0] == 0xC3,
                 "reserved mirror bytes must stay intact");
    report.Check("mirror remains writable after rejected Protect",
                 arena.IsWritable(mirror_slot, mirror_slot_size),
                 "rejected Protect must leave mirror writable");

    // Other reservations follow the same rules and cannot cover existing mappings.
    const std::uint32_t reserve_probe = 0x13000000;
    report.Check("normal Map outside mirror succeeds", arena.Map(reserve_probe, kPage * 2),
                 "ordinary mapping outside reservation must work");
    report.Check("Reserve over existing mapping rejected",
                 !arena.Reserve(reserve_probe, kPage), "Reserve must reject mapped pages");
    report.Check("Reserve partially over existing mapping rejected",
                 !arena.Reserve(reserve_probe + kPage, kPage), "Reserve must reject mapped pages");
    report.Check("Unmap normal mapping succeeds", arena.Unmap(reserve_probe, kPage * 2),
                 "ordinary Unmap must work");
    report.Check("Reserve freed range succeeds", arena.Reserve(reserve_probe, kPage * 0x20),
                 "Reserve may claim a free range");
    report.Check("Map over new reservation rejected", !arena.Map(reserve_probe, kPage),
                 "normal Map must reject a registered reservation");
    report.Check("MapReserved inside new reservation succeeds",
                 arena.MapReserved(reserve_probe, kPage), "MapReserved may commit its reservation");
    report.Check("Protect new reservation rejected",
                 !arena.Protect(reserve_probe, kPage, 3), "Protect must reject reserved pages");
    report.Check("Unmap new reservation rejected", !arena.Unmap(reserve_probe, kPage),
                 "Unmap must reject reserved pages");

    // A normal mapping and Protect outside reservations still behave normally.
    const std::uint32_t normal = 0x10000000;
    report.Check("normal Map succeeds", arena.Map(normal, kPage * 2),
                 "normal Map must work outside reservations");
    ByteAt(normal, 0)[0] = 0x5A;
    report.Check("normal Protect succeeds", arena.Protect(normal, kPage, 3),
                 "normal Protect must work outside reservations");
    report.Check("normal page still writable after Protect", arena.IsWritable(normal, kPage),
                 "Protect RW must keep page writable");
    report.Check("normal Unmap succeeds", arena.Unmap(normal, kPage * 2),
                 "normal Unmap must work outside reservations");
    report.Check("normal page unmapped", !arena.IsMapped(normal) && !arena.AnyMapped(normal, kPage),
                 "Unmap must clear normal mapping");

    // GuestMemory rejects reserved ranges before Carve and leaves live mappings alone.
    GuestMemory memory(arena, 0x20000000u, 0xC0000000u, 0xC0000000u, 0xD0000000u);
    std::int32_t error = 1;
    const std::uint32_t live = kMirrorBase - kPage * 2;
    const std::uint32_t live_map =
        memory.Map(live, kPage, kMapFixed | kMapPrivate | kMapAnonymous, -1, 0, &error);
    report.Check("GuestMemory fixed map below mirror succeeds",
                 live_map == live && error == 0,
                 detail::Format("ret=0x%08x error=%d", live_map, error));
    if (live_map == live) {
        ByteAt(live, 0)[0] = 0x6B;
        error = 0;
        const std::uint32_t spanning = memory.Map(
            live, kPage * 3, kMapFixed | kMapPrivate | kMapAnonymous, -1, 0, &error);
        report.Check("MAP_FIXED spanning into mirror rejected",
                     spanning == 0 && error == -ENOMEM,
                     detail::Format("ret=0x%08x error=%d", spanning, error));
        report.Check("rejected MAP_FIXED leaves live page mapped",
                     arena.IsMapped(live) && arena.IsWritable(live),
                     "Carve must not run before foreign check");
        report.Check("rejected MAP_FIXED leaves live data", ByteAt(live, 0)[0] == 0x6B,
                     "live mapping byte must stay intact");

        error = 0;
        const std::uint32_t replaced = memory.Map(
            mirror_slot, kPage, kMapFixed | kMapPrivate | kMapAnonymous, -1, 0, &error);
        report.Check("GuestMemory MAP_FIXED mirror rejected",
                     replaced == 0 && error == -ENOMEM,
                     detail::Format("ret=0x%08x error=%d", replaced, error));
        error = 0;
        const std::uint32_t no_replace = memory.Map(
            mirror_slot, kPage, kMapFixed | kMapFixedNoReplace | kMapPrivate | kMapAnonymous,
            -1, 0, &error);
        report.Check("GuestMemory MAP_FIXED_NOREPLACE mirror rejected",
                     no_replace == 0 && error == -EEXIST,
                     detail::Format("ret=0x%08x error=%d", no_replace, error));
        error = 0;
        const std::uint32_t hole = kMirrorBase + 0x40000;
        const std::uint32_t hole_fixed = memory.Map(
            hole, kPage, kMapFixed | kMapPrivate | kMapAnonymous, -1, 0, &error);
        report.Check("GuestMemory MAP_FIXED uncommitted mirror rejected",
                     hole_fixed == 0 && error == -ENOMEM,
                     detail::Format("ret=0x%08x error=%d", hole_fixed, error));
        report.Check("GuestMemory rejected mirror map leaves hole uncommitted",
                     !arena.IsMapped(hole), "reserved hole must stay unmapped");

        report.Check("GuestMemory Unmap mirror leaves mirror mapped",
                     memory.Unmap(mirror_first, kPage) && arena.IsMapped(mirror_first),
                     "guest munmap must not remove mirror pages");
        report.Check("GuestMemory Unmap reserved hole succeeds without mapping",
                     memory.Unmap(hole, kPage) && !arena.IsMapped(hole),
                     "guest munmap of reserved hole leaves it uncommitted");
        report.Check("GuestMemory mixed Unmap removes only live page",
                     memory.Unmap(live, kPage * 3) && !arena.IsMapped(live),
                     "guest munmap must remove live pieces only");
        report.Check("GuestMemory mixed Unmap leaves mirror data",
                     ByteAt(mirror_first, 0)[0] == 0xA1, "mirror byte must stay intact");

        report.Check("GuestMemory Advise reserved rejected",
                     memory.Advise(mirror_slot, kPage, 4) == -ENOMEM,
                     "madvise over reserved mirror must fail");
        report.Check("GuestMemory Advise does not purge mirror",
                     ByteAt(mirror_slot, 0)[0] == 0xB2, "madvise must not zero mirror bytes");
        report.Check("GuestMemory Sync uncommitted reserved rejected",
                     memory.Sync(hole, kPage, 4) == -ENOMEM,
                     "msync over uncommitted reserved page must fail");
        report.Check("GuestMemory Sync mapped mirror harmless",
                     memory.Sync(mirror_slot, mirror_slot_size, 4) == 0 &&
                         ByteAt(mirror_slot, 0)[0] == 0xB2,
                     "msync must not change mirror bytes");
    }

    // Normal GuestMemory non-fixed mapping still works outside the reservation.
    error = 1;
    const std::uint32_t anonymous = memory.Map(
        0, kPage * 3, kMapPrivate | kMapAnonymous, -1, 0, &error);
    report.Check("GuestMemory non-fixed anonymous map succeeds",
                 anonymous != 0 && error == 0 && arena.IsMapped(anonymous),
                 detail::Format("ret=0x%08x error=%d", anonymous, error));
    if (anonymous != 0) {
        report.Check("GuestMemory Unmap anonymous succeeds",
                     memory.Unmap(anonymous, kPage * 3) && !arena.IsMapped(anonymous),
                     "anonymous guest mapping must unmap normally");
    }

    // Concurrent Reserve and Map on the same page must never both succeed.
    bool races_ok = true;
    for (std::uint32_t round = 0; round < 32; ++round) {
        const std::uint32_t addr = 0x40000000u + round * 0x10000u;
        std::atomic<int> gate{0};
        bool reserved = false;
        bool mapped = false;
        std::thread reserver([&] {
            while (gate.load(std::memory_order_acquire) == 0) {
            }
            reserved = arena.Reserve(addr, kPage);
        });
        std::thread mapper([&] {
            while (gate.load(std::memory_order_acquire) == 0) {
            }
            mapped = arena.Map(addr, kPage);
        });
        gate.store(1, std::memory_order_release);
        reserver.join();
        mapper.join();
        if (reserved == mapped) {
            races_ok = false;
            report.Fail("Reserve/Map race exclusive",
                        detail::Format("round=%u reserved=%d mapped=%d", round, reserved, mapped));
            break;
        }
        if (reserved) {
            if (arena.IsMapped(addr) || !arena.AnyMapped(addr, kPage)) {
                races_ok = false;
                report.Fail("Reserve/Map race reserved state",
                            detail::Format("round=%u not occupied as expected", round));
                break;
            }
            if (arena.MapReserved(addr, kPage) == false || !arena.IsWritable(addr, kPage)) {
                races_ok = false;
                report.Fail("Reserve/Map race MapReserved commit",
                            detail::Format("round=%u reservation is not usable", round));
                break;
            }
        } else {
            if (!arena.IsMapped(addr) || arena.Reserve(addr, kPage)) {
                races_ok = false;
                report.Fail("Reserve/Map race mapped state",
                            detail::Format("round=%u mapping not exclusive", round));
                break;
            }
            if (!arena.Unmap(addr, kPage)) {
                races_ok = false;
                report.Fail("Reserve/Map race cleanup",
                            detail::Format("round=%u mapped page did not unmap", round));
                break;
            }
        }
    }
    report.Check("Reserve/Map race exclusive over 32 rounds", races_ok,
                 "exactly one of Reserve or Map must win each race");

    // The mirror reservation stays protected after all guest operations.
    report.Check("mirror range still reserved at end",
                 !arena.Reserve(kMirrorBase, kPage) && !arena.Map(kMirrorBase + 0x200000, kPage),
                 "reservation must last for the arena lifetime");
    report.Check("mirror blocks still intact at end",
                 ByteAt(mirror_first, 0)[0] == 0xA1 && ByteAt(mirror_slot, 0)[0] == 0xB2 &&
                     ByteAt(mirror_last, 0)[0] == 0xD4,
                 "mirror data must remain untouched after all tests");

    return SuiteReport{report.Text("armbat GuestArena reservation\n"), report.Failures()};
}

}  // namespace

SuiteReport RunGuestArenaSelftest() { return RunGuestArenaSelftestImpl(); }

}  // namespace armbat
