#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace armbat {

enum class S3tcFormat { kDxt1Rgb, kDxt1Rgba, kDxt3, kDxt5 };

// Decodes S3TC into tightly packed RGBA8888. Any size is valid; the blocks at
// the right and bottom edge are cut. Returns false and leaves `out` empty when
// `size` is too small for the dimensions.
bool DecodeS3tc(const void* data, std::size_t size, int width, int height, S3tcFormat format,
                std::vector<std::uint8_t>& out);

}  // namespace armbat
