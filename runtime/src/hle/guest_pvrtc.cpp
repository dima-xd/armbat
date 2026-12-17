// PVRTC software decoder for guest compressed textures.
//
// Adapted from the PowerVR SDK's PVRCore/texture/PVRTDecompress.cpp:
//   Copyright (c) Imagination Technologies Ltd.
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
// AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#include "armbat/pvrtc.h"

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <limits>
#include <vector>

namespace armbat {
namespace {

struct Pixel32 {
    std::uint8_t red;
    std::uint8_t green;
    std::uint8_t blue;
    std::uint8_t alpha;
};

struct Pixel128S {
    std::int32_t red;
    std::int32_t green;
    std::int32_t blue;
    std::int32_t alpha;
};

struct PvrtcWord {
    std::uint32_t modulationData;
    std::uint32_t colorData;
};

struct PvrtcWordIndices {
    int p[2];
    int q[2];
    int r[2];
    int s[2];
};

Pixel32 GetColorA(std::uint32_t colorData) {
    Pixel32 color{};
    if ((colorData & 0x8000u) != 0) {
        color.red = static_cast<std::uint8_t>((colorData & 0x7c00u) >> 10);
        color.green = static_cast<std::uint8_t>((colorData & 0x3e0u) >> 5);
        color.blue = static_cast<std::uint8_t>((colorData & 0x1eu) | ((colorData & 0x1eu) >> 4));
        color.alpha = 0xf;
    } else {
        color.red = static_cast<std::uint8_t>(((colorData & 0xf00u) >> 7) |
                                              ((colorData & 0xf00u) >> 11));
        color.green = static_cast<std::uint8_t>(((colorData & 0xf0u) >> 3) |
                                                ((colorData & 0xf0u) >> 7));
        color.blue = static_cast<std::uint8_t>(((colorData & 0xeu) << 1) |
                                               ((colorData & 0xeu) >> 2));
        color.alpha = static_cast<std::uint8_t>((colorData & 0x7000u) >> 11);
    }
    return color;
}

Pixel32 GetColorB(std::uint32_t colorData) {
    Pixel32 color{};
    if ((colorData & 0x80000000u) != 0) {
        color.red = static_cast<std::uint8_t>((colorData & 0x7c000000u) >> 26);
        color.green = static_cast<std::uint8_t>((colorData & 0x3e00000u) >> 21);
        color.blue = static_cast<std::uint8_t>((colorData & 0x1f0000u) >> 16);
        color.alpha = 0xf;
    } else {
        color.red = static_cast<std::uint8_t>(((colorData & 0xf000000u) >> 23) |
                                              ((colorData & 0xf000000u) >> 27));
        color.green = static_cast<std::uint8_t>(((colorData & 0xf00000u) >> 19) |
                                                ((colorData & 0xf00000u) >> 23));
        color.blue = static_cast<std::uint8_t>(((colorData & 0xf0000u) >> 15) |
                                               ((colorData & 0xf0000u) >> 19));
        color.alpha = static_cast<std::uint8_t>((colorData & 0x70000000u) >> 27);
    }
    return color;
}

void InterpolateColors(Pixel32 p, Pixel32 q, Pixel32 r, Pixel32 s, Pixel128S* pixel,
                       std::uint8_t bpp) {
    std::uint32_t wordWidth = 4;
    const std::uint32_t wordHeight = 4;
    if (bpp == 2) {
        wordWidth = 8;
    }

    Pixel128S hp{static_cast<std::int32_t>(p.red), static_cast<std::int32_t>(p.green),
                 static_cast<std::int32_t>(p.blue), static_cast<std::int32_t>(p.alpha)};
    const Pixel128S hq{static_cast<std::int32_t>(q.red), static_cast<std::int32_t>(q.green),
                       static_cast<std::int32_t>(q.blue), static_cast<std::int32_t>(q.alpha)};
    Pixel128S hr{static_cast<std::int32_t>(r.red), static_cast<std::int32_t>(r.green),
                 static_cast<std::int32_t>(r.blue), static_cast<std::int32_t>(r.alpha)};
    const Pixel128S hs{static_cast<std::int32_t>(s.red), static_cast<std::int32_t>(s.green),
                       static_cast<std::int32_t>(s.blue), static_cast<std::int32_t>(s.alpha)};

    const Pixel128S qMinusP{hq.red - hp.red, hq.green - hp.green, hq.blue - hp.blue,
                            hq.alpha - hp.alpha};
    const Pixel128S sMinusR{hs.red - hr.red, hs.green - hr.green, hs.blue - hr.blue,
                            hs.alpha - hr.alpha};

    hp.red *= wordWidth;
    hp.green *= wordWidth;
    hp.blue *= wordWidth;
    hp.alpha *= wordWidth;
    hr.red *= wordWidth;
    hr.green *= wordWidth;
    hr.blue *= wordWidth;
    hr.alpha *= wordWidth;

    if (bpp == 2) {
        for (std::uint32_t x = 0; x < wordWidth; ++x) {
            Pixel128S result{4 * hp.red, 4 * hp.green, 4 * hp.blue, 4 * hp.alpha};
            const Pixel128S dY{hr.red - hp.red, hr.green - hp.green, hr.blue - hp.blue,
                               hr.alpha - hp.alpha};
            for (std::uint32_t y = 0; y < wordHeight; ++y) {
                pixel[y * wordWidth + x].red = (result.red >> 7) + (result.red >> 2);
                pixel[y * wordWidth + x].green = (result.green >> 7) + (result.green >> 2);
                pixel[y * wordWidth + x].blue = (result.blue >> 7) + (result.blue >> 2);
                pixel[y * wordWidth + x].alpha = (result.alpha >> 5) + (result.alpha >> 1);
                result.red += dY.red;
                result.green += dY.green;
                result.blue += dY.blue;
                result.alpha += dY.alpha;
            }
            hp.red += qMinusP.red;
            hp.green += qMinusP.green;
            hp.blue += qMinusP.blue;
            hp.alpha += qMinusP.alpha;
            hr.red += sMinusR.red;
            hr.green += sMinusR.green;
            hr.blue += sMinusR.blue;
            hr.alpha += sMinusR.alpha;
        }
    } else {
        for (std::uint32_t y = 0; y < wordHeight; ++y) {
            Pixel128S result{4 * hp.red, 4 * hp.green, 4 * hp.blue, 4 * hp.alpha};
            const Pixel128S dY{hr.red - hp.red, hr.green - hp.green, hr.blue - hp.blue,
                               hr.alpha - hp.alpha};
            for (std::uint32_t x = 0; x < wordWidth; ++x) {
                pixel[y * wordWidth + x].red = (result.red >> 6) + (result.red >> 1);
                pixel[y * wordWidth + x].green = (result.green >> 6) + (result.green >> 1);
                pixel[y * wordWidth + x].blue = (result.blue >> 6) + (result.blue >> 1);
                pixel[y * wordWidth + x].alpha = (result.alpha >> 4) + result.alpha;
                result.red += dY.red;
                result.green += dY.green;
                result.blue += dY.blue;
                result.alpha += dY.alpha;
            }
            hp.red += qMinusP.red;
            hp.green += qMinusP.green;
            hp.blue += qMinusP.blue;
            hp.alpha += qMinusP.alpha;
            hr.red += sMinusR.red;
            hr.green += sMinusR.green;
            hr.blue += sMinusR.blue;
            hr.alpha += sMinusR.alpha;
        }
    }
}

void UnpackModulations(const PvrtcWord& word, int offsetX, int offsetY,
                       std::int32_t modulationValues[16][8], std::int32_t modulationModes[16][8],
                       std::uint8_t bpp) {
    std::uint32_t wordModMode = word.colorData & 0x1u;
    std::uint32_t modulationBits = word.modulationData;

    if (bpp == 2) {
        if (wordModMode) {
            if ((modulationBits & 0x1u) != 0) {
                if ((modulationBits & (0x1u << 20)) != 0) {
                    wordModMode = 3;
                } else {
                    wordModMode = 2;
                }
                if ((modulationBits & (0x1u << 21)) != 0) {
                    modulationBits |= (0x1u << 20);
                } else {
                    modulationBits &= ~(0x1u << 20);
                }
            }
            if ((modulationBits & 0x2u) != 0) {
                modulationBits |= 0x1u;
            } else {
                modulationBits &= ~0x1u;
            }
            for (std::uint8_t y = 0; y < 4; ++y) {
                for (std::uint8_t x = 0; x < 8; ++x) {
                    modulationModes[x + offsetX][y + offsetY] = static_cast<std::int32_t>(
                        wordModMode);
                    if (((x ^ y) & 1) == 0) {
                        modulationValues[x + offsetX][y + offsetY] =
                            static_cast<std::int32_t>(modulationBits & 3u);
                        modulationBits >>= 2;
                    }
                }
            }
        } else {
            for (std::uint8_t y = 0; y < 4; ++y) {
                for (std::uint8_t x = 0; x < 8; ++x) {
                    modulationModes[x + offsetX][y + offsetY] =
                        static_cast<std::int32_t>(wordModMode);
                    modulationValues[x + offsetX][y + offsetY] =
                        (modulationBits & 1u) != 0 ? 0x3 : 0x0;
                    modulationBits >>= 1;
                }
            }
        }
    } else if (wordModMode) {
        for (std::uint8_t y = 0; y < 4; ++y) {
            for (std::uint8_t x = 0; x < 4; ++x) {
                // 4bpp uses [y][x] here; pvrtcGetDecompressedPixels indexes its
                // transposed result as [y + x * wordHeight], matching the SDK.
                std::int32_t& value = modulationValues[y + offsetY][x + offsetX];
                value = static_cast<std::int32_t>(modulationBits & 3u);
                if (value == 1) {
                    value = 4;
                } else if (value == 2) {
                    // +10 marks the punch-through alpha code.
                    value = 14;
                } else if (value == 3) {
                    value = 8;
                }
                modulationBits >>= 2;
            }
        }
    } else {
        for (std::uint8_t y = 0; y < 4; ++y) {
            for (std::uint8_t x = 0; x < 4; ++x) {
                std::int32_t& value = modulationValues[y + offsetY][x + offsetX];
                value = static_cast<std::int32_t>(modulationBits & 3u) * 3;
                if (value > 3) {
                    value -= 1;
                }
                modulationBits >>= 2;
            }
        }
    }
}

std::int32_t GetModulationValues(const std::int32_t modulationValues[16][8],
                                 const std::int32_t modulationModes[16][8], int xPos, int yPos,
                                 std::uint8_t bpp) {
    if (bpp == 2) {
        static constexpr std::int32_t kRepVals0[4] = {0, 3, 5, 8};
        if (modulationModes[xPos][yPos] == 0) {
            return kRepVals0[modulationValues[xPos][yPos]];
        }
        if (((xPos ^ yPos) & 1) == 0) {
            return kRepVals0[modulationValues[xPos][yPos]];
        }
        if (modulationModes[xPos][yPos] == 1) {
            return (kRepVals0[modulationValues[xPos][yPos - 1]] +
                    kRepVals0[modulationValues[xPos][yPos + 1]] +
                    kRepVals0[modulationValues[xPos - 1][yPos]] +
                    kRepVals0[modulationValues[xPos + 1][yPos]] + 2) /
                   4;
        }
        if (modulationModes[xPos][yPos] == 2) {
            return (kRepVals0[modulationValues[xPos - 1][yPos]] +
                    kRepVals0[modulationValues[xPos + 1][yPos]] + 1) /
                   2;
        }
        return (kRepVals0[modulationValues[xPos][yPos - 1]] +
                kRepVals0[modulationValues[xPos][yPos + 1]] + 1) /
               2;
    }
    if (bpp == 4) {
        return modulationValues[xPos][yPos];
    }
    return 0;
}

void GetDecompressedPixels(const PvrtcWord& p, const PvrtcWord& q, const PvrtcWord& r,
                           const PvrtcWord& s, Pixel32* colorData, std::uint8_t bpp) {
    std::int32_t modulationValues[16][8];
    std::int32_t modulationModes[16][8];
    Pixel128S upscaledColorA[32];
    Pixel128S upscaledColorB[32];

    std::uint32_t wordWidth = 4;
    const std::uint32_t wordHeight = 4;
    if (bpp == 2) {
        wordWidth = 8;
    }

    UnpackModulations(p, 0, 0, modulationValues, modulationModes, bpp);
    UnpackModulations(q, static_cast<int>(wordWidth), 0, modulationValues, modulationModes, bpp);
    UnpackModulations(r, 0, static_cast<int>(wordHeight), modulationValues, modulationModes, bpp);
    UnpackModulations(s, static_cast<int>(wordWidth), static_cast<int>(wordHeight),
                      modulationValues, modulationModes, bpp);

    InterpolateColors(GetColorA(p.colorData), GetColorA(q.colorData), GetColorA(r.colorData),
                      GetColorA(s.colorData), upscaledColorA, bpp);
    InterpolateColors(GetColorB(p.colorData), GetColorB(q.colorData), GetColorB(r.colorData),
                      GetColorB(s.colorData), upscaledColorB, bpp);

    for (std::uint32_t y = 0; y < wordHeight; ++y) {
        for (std::uint32_t x = 0; x < wordWidth; ++x) {
            std::int32_t mod = GetModulationValues(
                modulationValues, modulationModes, static_cast<int>(x + wordWidth / 2),
                static_cast<int>(y + wordHeight / 2), bpp);
            bool punchthroughAlpha = false;
            if (mod > 10) {
                punchthroughAlpha = true;
                mod -= 10;
            }

            Pixel128S result{};
            result.red = (upscaledColorA[y * wordWidth + x].red * (8 - mod) +
                          upscaledColorB[y * wordWidth + x].red * mod) /
                         8;
            result.green = (upscaledColorA[y * wordWidth + x].green * (8 - mod) +
                            upscaledColorB[y * wordWidth + x].green * mod) /
                           8;
            result.blue = (upscaledColorA[y * wordWidth + x].blue * (8 - mod) +
                           upscaledColorB[y * wordWidth + x].blue * mod) /
                          8;
            if (punchthroughAlpha) {
                result.alpha = 0;
            } else {
                result.alpha = (upscaledColorA[y * wordWidth + x].alpha * (8 - mod) +
                                upscaledColorB[y * wordWidth + x].alpha * mod) /
                               8;
            }

            const std::size_t at = bpp == 2 ? y * wordWidth + x : y + x * wordHeight;
            colorData[at].red = static_cast<std::uint8_t>(result.red);
            colorData[at].green = static_cast<std::uint8_t>(result.green);
            colorData[at].blue = static_cast<std::uint8_t>(result.blue);
            colorData[at].alpha = static_cast<std::uint8_t>(result.alpha);
        }
    }
}

std::uint32_t WrapWordIndex(std::uint32_t numWords, int word) {
    const int wrapped = (word + static_cast<int>(numWords)) % static_cast<int>(numWords);
    return static_cast<std::uint32_t>(wrapped);
}

bool IsPowerOf2(std::uint32_t input) {
    if (input == 0) {
        return false;
    }
    const std::uint32_t minus1 = input - 1;
    return (input | minus1) == (input ^ minus1);
}

std::uint32_t TwiddleUV(std::uint32_t xSize, std::uint32_t ySize, std::uint32_t xPos,
                        std::uint32_t yPos) {
    std::uint32_t minDimension = xSize;
    std::uint32_t maxValue = yPos;
    std::uint32_t twiddled = 0;
    std::uint32_t srcBitPos = 1;
    std::uint32_t dstBitPos = 1;
    int shiftCount = 0;

    if (ySize < xSize) {
        minDimension = ySize;
        maxValue = xPos;
    }

    while (srcBitPos < minDimension) {
        if ((yPos & srcBitPos) != 0) {
            twiddled |= dstBitPos;
        }
        if ((xPos & srcBitPos) != 0) {
            twiddled |= (dstBitPos << 1);
        }
        srcBitPos <<= 1;
        dstBitPos <<= 2;
        ++shiftCount;
    }

    maxValue >>= shiftCount;
    twiddled |= (maxValue << (2 * shiftCount));
    return twiddled;
}

void MapDecompressedData(std::uint8_t* output, std::uint32_t width, const Pixel32* word,
                         const PvrtcWordIndices& words, std::uint8_t bpp) {
    std::uint32_t wordWidth = 4;
    const std::uint32_t wordHeight = 4;
    if (bpp == 2) {
        wordWidth = 8;
    }
    const auto emit = [&](std::uint32_t x, std::uint32_t y, const Pixel32& pixel) {
        std::uint8_t* const dst =
            output + (static_cast<std::size_t>(y) * width + x) * 4;
        dst[0] = pixel.red;
        dst[1] = pixel.green;
        dst[2] = pixel.blue;
        dst[3] = pixel.alpha;
    };
    for (std::uint32_t y = 0; y < wordHeight / 2; ++y) {
        for (std::uint32_t x = 0; x < wordWidth / 2; ++x) {
            emit(static_cast<std::uint32_t>(words.p[0]) * wordWidth + x + wordWidth / 2,
                 static_cast<std::uint32_t>(words.p[1]) * wordHeight + y + wordHeight / 2,
                 word[y * wordWidth + x]);
            emit(static_cast<std::uint32_t>(words.q[0]) * wordWidth + x,
                 static_cast<std::uint32_t>(words.q[1]) * wordHeight + y + wordHeight / 2,
                 word[y * wordWidth + x + wordWidth / 2]);
            emit(static_cast<std::uint32_t>(words.r[0]) * wordWidth + x + wordWidth / 2,
                 static_cast<std::uint32_t>(words.r[1]) * wordHeight + y,
                 word[(y + wordHeight / 2) * wordWidth + x]);
            emit(static_cast<std::uint32_t>(words.s[0]) * wordWidth + x,
                 static_cast<std::uint32_t>(words.s[1]) * wordHeight + y,
                 word[(y + wordHeight / 2) * wordWidth + x + wordWidth / 2]);
        }
    }
}

void DecompressWords(const std::vector<std::uint32_t>& words, std::uint8_t* output,
                     std::uint32_t width, std::uint32_t height, std::uint8_t bpp) {
    std::uint32_t wordWidth = 4;
    const std::uint32_t wordHeight = 4;
    if (bpp == 2) {
        wordWidth = 8;
    }

    const int numXWords = static_cast<int>(width / wordWidth);
    const int numYWords = static_cast<int>(height / wordHeight);
    PvrtcWordIndices indices{};
    std::vector<Pixel32> pixels(static_cast<std::size_t>(wordWidth) * wordHeight);

    for (int wordY = -1; wordY < numYWords - 1; ++wordY) {
        for (int wordX = -1; wordX < numXWords - 1; ++wordX) {
            indices.p[0] = static_cast<int>(WrapWordIndex(static_cast<std::uint32_t>(numXWords),
                                                          wordX));
            indices.p[1] = static_cast<int>(WrapWordIndex(static_cast<std::uint32_t>(numYWords),
                                                          wordY));
            indices.q[0] = static_cast<int>(WrapWordIndex(static_cast<std::uint32_t>(numXWords),
                                                          wordX + 1));
            indices.q[1] = indices.p[1];
            indices.r[0] = indices.p[0];
            indices.r[1] = static_cast<int>(WrapWordIndex(static_cast<std::uint32_t>(numYWords),
                                                          wordY + 1));
            indices.s[0] = indices.q[0];
            indices.s[1] = indices.r[1];

            const std::uint32_t offsets[4] = {
                TwiddleUV(static_cast<std::uint32_t>(numXWords),
                          static_cast<std::uint32_t>(numYWords),
                          static_cast<std::uint32_t>(indices.p[0]),
                          static_cast<std::uint32_t>(indices.p[1])) *
                    2,
                TwiddleUV(static_cast<std::uint32_t>(numXWords),
                          static_cast<std::uint32_t>(numYWords),
                          static_cast<std::uint32_t>(indices.q[0]),
                          static_cast<std::uint32_t>(indices.q[1])) *
                    2,
                TwiddleUV(static_cast<std::uint32_t>(numXWords),
                          static_cast<std::uint32_t>(numYWords),
                          static_cast<std::uint32_t>(indices.r[0]),
                          static_cast<std::uint32_t>(indices.r[1])) *
                    2,
                TwiddleUV(static_cast<std::uint32_t>(numXWords),
                          static_cast<std::uint32_t>(numYWords),
                          static_cast<std::uint32_t>(indices.s[0]),
                          static_cast<std::uint32_t>(indices.s[1])) *
                    2,
            };

            const PvrtcWord p{words[offsets[0]], words[offsets[0] + 1]};
            const PvrtcWord q{words[offsets[1]], words[offsets[1] + 1]};
            const PvrtcWord r{words[offsets[2]], words[offsets[2] + 1]};
            const PvrtcWord s{words[offsets[3]], words[offsets[3] + 1]};

            GetDecompressedPixels(p, q, r, s, pixels.data(), bpp);
            MapDecompressedData(output, width, pixels.data(), indices, bpp);
        }
    }
}

}  // namespace

bool DecodePvrtc(const void* data, std::size_t size, int width, int height, bool two_bit,
                 bool has_alpha, std::vector<std::uint8_t>& out) {
    out.clear();
    if (data == nullptr || width <= 0 || height <= 0) {
        return false;
    }

    const std::uint8_t bpp = two_bit ? 2 : 4;
    const std::uint32_t wordWidth = two_bit ? 8 : 4;
    const std::uint32_t wordHeight = 4;
    const std::uint32_t minWidth = two_bit ? 16 : 8;
    const std::uint32_t minHeight = 8;
    const std::uint32_t trueWidth =
        static_cast<std::uint32_t>(width) < minWidth ? minWidth : static_cast<std::uint32_t>(width);
    const std::uint32_t trueHeight = static_cast<std::uint32_t>(height) < minHeight
                                         ? minHeight
                                         : static_cast<std::uint32_t>(height);

    if (trueWidth % wordWidth != 0 || trueHeight % wordHeight != 0) {
        return false;
    }
    const std::uint32_t numXWords = trueWidth / wordWidth;
    const std::uint32_t numYWords = trueHeight / wordHeight;
    if (!IsPowerOf2(numXWords) || !IsPowerOf2(numYWords)) {
        return false;
    }

    const std::uint64_t wordCount = static_cast<std::uint64_t>(numXWords) * numYWords;
    const std::uint64_t compressedBytes = wordCount * 8;
    if (compressedBytes > size ||
        compressedBytes > std::numeric_limits<std::size_t>::max() / 4) {
        return false;
    }

    const std::uint64_t truePixels =
        static_cast<std::uint64_t>(trueWidth) * static_cast<std::uint64_t>(trueHeight);
    const std::uint64_t requestedPixels =
        static_cast<std::uint64_t>(width) * static_cast<std::uint64_t>(height);
    if (truePixels > std::numeric_limits<std::size_t>::max() / 4 ||
        requestedPixels > std::numeric_limits<std::size_t>::max() / 4) {
        return false;
    }

    // Copy into aligned 32-bit words instead of casting the caller's buffer:
    // a PBO staging vector or guest pointer is not guaranteed to be 4-byte
    // aligned for the uint32_t loads the decoder performs.
    std::vector<std::uint32_t> words(static_cast<std::size_t>(wordCount) * 2);
    std::memcpy(words.data(), data, static_cast<std::size_t>(compressedBytes));

    const bool needsCrop = trueWidth != static_cast<std::uint32_t>(width) ||
                           trueHeight != static_cast<std::uint32_t>(height);
    if (!needsCrop) {
        out.assign(static_cast<std::size_t>(requestedPixels) * 4, 0);
        DecompressWords(words, out.data(), trueWidth, trueHeight, bpp);
    } else {
        std::vector<std::uint8_t> full(static_cast<std::size_t>(truePixels) * 4, 0);
        DecompressWords(words, full.data(), trueWidth, trueHeight, bpp);
        out.assign(static_cast<std::size_t>(requestedPixels) * 4, 0);
        for (int y = 0; y < height; ++y) {
            std::memcpy(out.data() + static_cast<std::size_t>(y) * width * 4,
                        full.data() + static_cast<std::size_t>(y) * trueWidth * 4,
                        static_cast<std::size_t>(width) * 4);
        }
    }

    if (!has_alpha) {
        for (std::size_t i = 0; i < out.size(); i += 4) {
            out[i + 3] = 255;
        }
    }
    return true;
}

}  // namespace armbat
