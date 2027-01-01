#include "armbat/guest_dex.h"

#include <algorithm>
#include <cstring>

namespace armbat {
namespace {

constexpr std::size_t kDexHeaderSize = 0x70;

std::uint32_t ReadLe32(const std::uint8_t* data) {
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8) |
           (static_cast<std::uint32_t>(data[2]) << 16) |
           (static_cast<std::uint32_t>(data[3]) << 24);
}

bool IsDexImage(const std::uint8_t* data, std::size_t available, std::size_t* total) {
    if (available < kDexHeaderSize || std::memcmp(data, "dex\n", 4) != 0 || data[7] != 0) {
        return false;
    }
    for (int index = 4; index < 7; ++index) {
        if (data[index] < '0' || data[index] > '9') {
            return false;
        }
    }
    const std::uint32_t header_size = ReadLe32(data + 0x24);
    if (header_size < kDexHeaderSize || header_size > 0x80 ||
        ReadLe32(data + 0x28) != 0x12345678) {
        return false;
    }
    const std::uint32_t file_size = ReadLe32(data + 0x20);
    if (file_size < header_size || file_size > available) {
        return false;
    }
    const std::uint64_t data_end =
        static_cast<std::uint64_t>(ReadLe32(data + 0x6c)) + ReadLe32(data + 0x68);
    if (data_end > file_size) {
        return false;
    }
    const std::uint32_t map_off = ReadLe32(data + 0x34);
    if (map_off != 0 && (map_off < header_size || map_off + 4 > file_size)) {
        return false;
    }
    std::uint32_t first = 1;
    std::uint32_t second = 0;
    for (std::uint32_t index = 12; index < file_size; ++index) {
        first = (first + data[index]) % 65521;
        second = (second + first) % 65521;
    }
    if (((second << 16) | first) != ReadLe32(data + 8)) {
        return false;
    }
    *total = file_size;
    return true;
}

}  // namespace

std::vector<GuestDexImage> ScanGuestDexImages(GuestArena& arena) {
    std::vector<GuestDexImage> images;
    GuestArena::ReadLease lease = arena.LockForRead();
    if (!lease.ok()) {
        return images;
    }
    const auto* base = reinterpret_cast<const std::uint8_t*>(arena.Base());
    for (const auto& [start, length] : arena.WritableRanges()) {
        if (length < kDexHeaderSize) {
            continue;
        }
        const std::uint8_t* region = base + start;
        std::size_t offset = 0;
        while (offset + kDexHeaderSize <= length) {
            const void* hit = std::memchr(region + offset, 'd', length - offset);
            if (hit == nullptr) {
                break;
            }
            offset = static_cast<const std::uint8_t*>(hit) - region;
            if (offset + kDexHeaderSize > length) {
                break;
            }
            std::size_t dex_size = 0;
            if (!IsDexImage(region + offset, length - offset, &dex_size)) {
                ++offset;
                continue;
            }
            const std::uint32_t checksum = ReadLe32(region + offset + 8);
            bool duplicate = false;
            for (const GuestDexImage& existing : images) {
                if (existing.bytes.size() == dex_size &&
                    ReadLe32(existing.bytes.data() + 8) == checksum) {
                    duplicate = true;
                    break;
                }
            }
            if (!duplicate) {
                GuestDexImage image;
                image.address = start + static_cast<std::uint32_t>(offset);
                image.bytes.assign(region + offset, region + offset + dex_size);
                images.push_back(std::move(image));
            }
            offset += dex_size;
        }
    }
    return images;
}

}  // namespace armbat
