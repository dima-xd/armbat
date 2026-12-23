// S3TC software decoder for guest compressed textures, written from the block
// layouts in the EXT_texture_compression_s3tc specification.

#include "armbat/s3tc.h"

#include <algorithm>
#include <cstring>

namespace armbat {
namespace {

std::uint64_t LoadLittle(const std::uint8_t* bytes, int count) {
    std::uint64_t value = 0;
    for (int i = count - 1; i >= 0; --i) {
        value = (value << 8) | bytes[i];
    }
    return value;
}

struct Rgb {
    int r, g, b;
};

Rgb Expand565(unsigned value) {
    const int r = static_cast<int>(value >> 11 & 31);
    const int g = static_cast<int>(value >> 5 & 63);
    const int b = static_cast<int>(value & 31);
    return {r << 3 | r >> 2, g << 2 | g >> 4, b << 3 | b >> 2};
}

Rgb Mix(const Rgb& a, const Rgb& b, int wa, int wb) {
    const int sum = wa + wb;
    return {(a.r * wa + b.r * wb) / sum, (a.g * wa + b.g * wb) / sum, (a.b * wa + b.b * wb) / sum};
}

// The 8-byte colour half every format shares. Only DXT1 has the mode with three
// colours and black, which the RGBA variant makes transparent.
void DecodeColors(const std::uint8_t* block, S3tcFormat format, std::uint8_t* tile) {
    const auto c0 = static_cast<unsigned>(LoadLittle(block, 2));
    const auto c1 = static_cast<unsigned>(LoadLittle(block + 2, 2));
    const auto indices = static_cast<std::uint32_t>(LoadLittle(block + 4, 4));
    const bool dxt1 = format == S3tcFormat::kDxt1Rgb || format == S3tcFormat::kDxt1Rgba;
    const bool three = dxt1 && c0 <= c1;
    Rgb colors[4] = {Expand565(c0), Expand565(c1), {}, {}};
    if (three) {
        colors[2] = Mix(colors[0], colors[1], 1, 1);
    } else {
        colors[2] = Mix(colors[0], colors[1], 2, 1);
        colors[3] = Mix(colors[0], colors[1], 1, 2);
    }
    for (int i = 0; i < 16; ++i) {
        const unsigned index = indices >> (i * 2) & 3;
        tile[i * 4] = static_cast<std::uint8_t>(colors[index].r);
        tile[i * 4 + 1] = static_cast<std::uint8_t>(colors[index].g);
        tile[i * 4 + 2] = static_cast<std::uint8_t>(colors[index].b);
        tile[i * 4 + 3] = three && index == 3 && format == S3tcFormat::kDxt1Rgba ? 0 : 255;
    }
}

void DecodeDxt3Alpha(const std::uint8_t* block, std::uint8_t* tile) {
    const std::uint64_t alpha = LoadLittle(block, 8);
    for (int i = 0; i < 16; ++i) {
        tile[i * 4 + 3] = static_cast<std::uint8_t>((alpha >> (i * 4) & 15) * 17);
    }
}

void DecodeDxt5Alpha(const std::uint8_t* block, std::uint8_t* tile) {
    int levels[8] = {block[0], block[1], 0, 0, 0, 0, 0, 255};
    const int steps = levels[0] > levels[1] ? 7 : 5;
    for (int i = 1; i < steps; ++i) {
        levels[i + 1] = (levels[0] * (steps - i) + levels[1] * i) / steps;
    }
    const std::uint64_t indices = LoadLittle(block + 2, 6);
    for (int i = 0; i < 16; ++i) {
        tile[i * 4 + 3] = static_cast<std::uint8_t>(levels[indices >> (i * 3) & 7]);
    }
}

}  // namespace

bool DecodeS3tc(const void* data, std::size_t size, int width, int height, S3tcFormat format,
                std::vector<std::uint8_t>& out) {
    out.clear();
    if (data == nullptr || width <= 0 || height <= 0) {
        return false;
    }
    const bool dxt1 = format == S3tcFormat::kDxt1Rgb || format == S3tcFormat::kDxt1Rgba;
    const std::size_t block_size = dxt1 ? 8 : 16;
    const std::size_t blocks_x = (static_cast<std::size_t>(width) + 3) / 4;
    const std::size_t blocks_y = (static_cast<std::size_t>(height) + 3) / 4;
    if (size / block_size / blocks_x < blocks_y) {
        return false;
    }
    const std::size_t stride = static_cast<std::size_t>(width) * 4;
    out.resize(stride * static_cast<std::size_t>(height));
    const auto* block = static_cast<const std::uint8_t*>(data);
    for (std::size_t by = 0; by < blocks_y; ++by) {
        const std::size_t rows = std::min<std::size_t>(4, static_cast<std::size_t>(height) - by * 4);
        for (std::size_t bx = 0; bx < blocks_x; ++bx, block += block_size) {
            std::uint8_t tile[64];
            DecodeColors(dxt1 ? block : block + 8, format, tile);
            if (format == S3tcFormat::kDxt3) {
                DecodeDxt3Alpha(block, tile);
            } else if (format == S3tcFormat::kDxt5) {
                DecodeDxt5Alpha(block, tile);
            }
            const std::size_t bytes = std::min<std::size_t>(16, stride - bx * 16);
            for (std::size_t y = 0; y < rows; ++y) {
                std::memcpy(out.data() + (by * 4 + y) * stride + bx * 16, tile + y * 16, bytes);
            }
        }
    }
    return true;
}

}  // namespace armbat
