#pragma once

#include <cstdint>
#include <vector>

#include "armbat/guest_arena.h"

namespace armbat {

struct GuestDexImage {
    std::uint32_t address = 0;
    std::vector<std::uint8_t> bytes;
};

// Valid, distinct dex files held in writable guest memory, in address order.
std::vector<GuestDexImage> ScanGuestDexImages(GuestArena& arena);

}  // namespace armbat
