// Guest dex scanning finds only validated writable images and drops duplicates.
#include <sys/mman.h>

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "armbat/guest_arena.h"
#include "armbat/guest_dex.h"

namespace {

int failures = 0;

void Check(bool condition, const char* what) {
    std::printf("  %s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

void Put32(std::vector<std::uint8_t>& data, std::size_t offset, std::uint32_t value) {
    data[offset] = static_cast<std::uint8_t>(value);
    data[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    data[offset + 2] = static_cast<std::uint8_t>(value >> 16);
    data[offset + 3] = static_cast<std::uint8_t>(value >> 24);
}

std::vector<std::uint8_t> MakeDex(std::size_t size, std::uint8_t fill) {
    std::vector<std::uint8_t> data(size, fill);
    std::memcpy(data.data(), "dex\n035\0", 8);
    Put32(data, 0x20, static_cast<std::uint32_t>(size));
    Put32(data, 0x24, 0x70);
    Put32(data, 0x28, 0x12345678);
    std::uint32_t first = 1;
    std::uint32_t second = 0;
    for (std::size_t index = 12; index < size; ++index) {
        first = (first + data[index]) % 65521;
        second = (second + first) % 65521;
    }
    Put32(data, 8, (second << 16) | first);
    return data;
}

}  // namespace

int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    armbat::GuestArena arena(16u << 20);
    Check(arena.Ok(), "arena mapped");
    if (!arena.Ok()) {
        return 2;
    }
    constexpr std::uint32_t kRange = 0x00100000;
    constexpr std::uint32_t kRangeSize = 0x4000;
    constexpr std::uint32_t kReadOnly = 0x00200000;
    constexpr std::uint32_t kReadOnlySize = 0x2000;
    if (!arena.Map(kRange, kRangeSize) || !arena.Map(kReadOnly, kReadOnlySize)) {
        std::printf("map failed\n");
        return 2;
    }
    const std::vector<std::uint8_t> dex_a = MakeDex(0x200, 0x11);
    const std::vector<std::uint8_t> dex_b = MakeDex(0x200, 0x22);
    std::vector<std::uint8_t> corrupt = dex_b;
    corrupt[8] ^= 0x55;
    const std::vector<std::uint8_t> dex_c = MakeDex(0x200, 0x33);
    std::vector<std::uint8_t> truncated = MakeDex(0x200, 0x44);
    auto write = [&](std::uint32_t address, const std::vector<std::uint8_t>& bytes) {
        std::memcpy(arena.Ptr(address), bytes.data(), bytes.size());
    };
    write(kRange + 0x40, dex_a);
    write(kRange + 0x1040, dex_a);
    write(kRange + 0x2040, corrupt);
    write(kRange + 0x3040, dex_b);
    write(kRange + kRangeSize - 0x80, truncated);
    write(kReadOnly + 0x40, dex_c);
    arena.Protect(kReadOnly, kReadOnlySize, PROT_READ);

    const std::vector<armbat::GuestDexImage> images = armbat::ScanGuestDexImages(arena);
    Check(images.size() == 2, "two distinct writable valid dex images");
    if (images.size() == 2) {
        Check(images[0].address == kRange + 0x40, "first dex address");
        Check(images[0].bytes == dex_a, "first dex bytes");
        Check(images[1].address == kRange + 0x3040, "second dex address");
        Check(images[1].bytes == dex_b, "second dex bytes");
    }
    arena.Protect(kReadOnly, kReadOnlySize, PROT_READ | PROT_WRITE);
    const std::vector<armbat::GuestDexImage> writable = armbat::ScanGuestDexImages(arena);
    Check(writable.size() == 3, "read-only dex becomes visible when writable");
    std::printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
