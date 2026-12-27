// Checks the S3TC decoder against texels worked out by hand from the
// EXT_texture_compression_s3tc specification, then the GLES handlers that use
// it, and the ones for ETC1 storage: what a guest reads back from a texture it
// uploaded, on the device's own driver in a pbuffer context.
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include <array>
#include <initializer_list>
#include <string>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_container.h"
#include "armbat/hle.h"
#include "armbat/s3tc.h"

namespace {

using armbat::DecodeS3tc;
using armbat::S3tcFormat;
using Bytes = std::vector<std::uint8_t>;
using Texel = std::array<int, 4>;

constexpr std::uint32_t kReturnTrap = 0x00001000;
constexpr std::uint32_t kStack = 0x00100000;
constexpr std::uint32_t kStackSize = 0x00010000;
constexpr std::uint32_t kData = 0x00200000;
constexpr std::uint32_t kDataSize = 0x00010000;
constexpr std::uint32_t kStubBase = 0x00e00000;
// The names of GL_EXT_texture_compression_s3tc, in the order of S3tcFormat.
constexpr GLenum kDxt1Rgb = 0x83f0;
constexpr GLenum kDxt1Rgba = 0x83f1;
constexpr GLenum kDxt3 = 0x83f2;
constexpr GLenum kDxt5 = 0x83f3;
constexpr GLenum kEtc1 = 0x8d64;

constexpr unsigned kRed = 0xf800;
constexpr unsigned kGreen = 0x07e0;
constexpr unsigned kBlue = 0x001f;
// Every row holds the indices 0, 1, 2 and 3 from left to right.
constexpr std::uint32_t kAllIndices = 0xe4e4e4e4;

int failures = 0;

void Check(bool condition, const char* what) {
    printf("  %s %s\n", condition ? "ok  " : "FAIL", what);
    if (!condition) {
        ++failures;
    }
}

Bytes Little(std::uint64_t value, int count) {
    Bytes out;
    for (int i = 0; i < count; ++i) {
        out.push_back(static_cast<std::uint8_t>(value >> (i * 8)));
    }
    return out;
}

Bytes operator+(Bytes left, const Bytes& right) {
    left.insert(left.end(), right.begin(), right.end());
    return left;
}

Bytes Color(unsigned c0, unsigned c1, std::uint32_t indices) {
    return Little(c0, 2) + Little(c1, 2) + Little(indices, 4);
}

// Texel i has the index i % 8.
Bytes Dxt5Alpha(int a0, int a1) {
    std::uint64_t indices = 0;
    for (int i = 0; i < 16; ++i) {
        indices |= static_cast<std::uint64_t>(i % 8) << (i * 3);
    }
    return Little(static_cast<std::uint64_t>(a0 | a1 << 8), 2) + Little(indices, 6);
}

Bytes Decode(const Bytes& data, int width, int height, S3tcFormat format) {
    Bytes out;
    DecodeS3tc(data.data(), data.size(), width, height, format, out);
    return out;
}

Texel At(const Bytes& pixels, int width, int x, int y) {
    const std::size_t at = static_cast<std::size_t>(y * width + x) * 4;
    if (at + 4 > pixels.size()) {
        return {-1, -1, -1, -1};
    }
    return {pixels[at], pixels[at + 1], pixels[at + 2], pixels[at + 3]};
}

// Whether each row of a 4x4 image is `row`.
bool Rows(const Bytes& pixels, const std::array<Texel, 4>& row) {
    for (int i = 0; i < 16; ++i) {
        if (At(pixels, 4, i % 4, i / 4) != row[static_cast<std::size_t>(i % 4)]) {
            return false;
        }
    }
    return pixels.size() == 64;
}

bool Alphas(const Bytes& pixels, const std::array<int, 8>& expected) {
    for (int i = 0; i < 16; ++i) {
        if (At(pixels, 4, i % 4, i / 4)[3] != expected[static_cast<std::size_t>(i % 8)]) {
            return false;
        }
    }
    return pixels.size() == 64;
}

const std::array<Texel, 4> kFourColors = {
    {{255, 0, 0, 255}, {0, 0, 255, 255}, {170, 0, 85, 255}, {85, 0, 170, 255}}};

void DecoderTests() {
    printf("DXT1\n");
    const Bytes four = Color(kRed, kBlue, kAllIndices);
    Check(Rows(Decode(four, 4, 4, S3tcFormat::kDxt1Rgb), kFourColors), "RGB, four colours");
    Check(Rows(Decode(four, 4, 4, S3tcFormat::kDxt1Rgba), kFourColors),
          "RGBA, four colours are all opaque");
    const Bytes three = Color(kBlue, kRed, kAllIndices);
    Check(Rows(Decode(three, 4, 4, S3tcFormat::kDxt1Rgb),
               {{{0, 0, 255, 255}, {255, 0, 0, 255}, {127, 0, 127, 255}, {0, 0, 0, 255}}}),
          "RGB, three colours and opaque black");
    Check(Rows(Decode(three, 4, 4, S3tcFormat::kDxt1Rgba),
               {{{0, 0, 255, 255}, {255, 0, 0, 255}, {127, 0, 127, 255}, {0, 0, 0, 0}}}),
          "RGBA, three colours and transparent black");
    Check(Rows(Decode(Color(kGreen, kGreen, kAllIndices), 4, 4, S3tcFormat::kDxt1Rgba),
               {{{0, 255, 0, 255}, {0, 255, 0, 255}, {0, 255, 0, 255}, {0, 0, 0, 0}}}),
          "RGBA, equal colours have the transparent one, too");
    const Bytes rows = Decode(Color(kRed, kBlue, 0xffaa5500), 4, 4, S3tcFormat::kDxt1Rgb);
    bool ordered = true;
    for (int y = 0; y < 4; ++y) {
        ordered = ordered && At(rows, 4, 0, y) == kFourColors[static_cast<std::size_t>(y)];
    }
    Check(ordered, "the first index byte is the top row");
    Check(At(Decode(Color(0x8410, 0, 0), 4, 4, S3tcFormat::kDxt1Rgb), 4, 0, 0) ==
              Texel{132, 130, 132, 255},
          "565 expands by repeating the high bits");

    printf("DXT3\n");
    const Bytes explicit_alpha = Little(0xfedcba9876543210, 8);
    const Bytes dxt3 = Decode(explicit_alpha + four, 4, 4, S3tcFormat::kDxt3);
    bool nibbles = dxt3.size() == 64;
    for (int i = 0; i < 16; ++i) {
        nibbles = nibbles && At(dxt3, 4, i % 4, i / 4)[3] == i * 17;
    }
    Check(nibbles, "each texel has its own alpha");
    const Texel mixed = At(Decode(explicit_alpha + three, 4, 4, S3tcFormat::kDxt3), 4, 3, 0);
    Check(mixed == Texel{170, 0, 85, 51}, "always four colours, whatever their order");

    printf("DXT5\n");
    Check(Alphas(Decode(Dxt5Alpha(255, 0) + four, 4, 4, S3tcFormat::kDxt5),
                 {255, 0, 218, 182, 145, 109, 72, 36}),
          "eight levels of alpha");
    Check(Alphas(Decode(Dxt5Alpha(0, 255) + four, 4, 4, S3tcFormat::kDxt5),
                 {0, 255, 51, 102, 153, 204, 0, 255}),
          "six levels, 0 and 255");
    const Texel fifth = At(Decode(Dxt5Alpha(255, 0) + three, 4, 4, S3tcFormat::kDxt5), 4, 3, 0);
    Check(fifth == Texel{170, 0, 85, 182}, "always four colours, whatever their order");

    printf("partial blocks\n");
    const Bytes solid = Color(kRed, 0, 0) + Color(kBlue, 0, 0) + Color(kGreen, 0, 0) +
                        Color(0xffff, 0, 0);
    const Bytes cut = Decode(solid, 5, 6, S3tcFormat::kDxt1Rgb);
    Check(cut.size() == 5 * 6 * 4 && At(cut, 5, 3, 3) == Texel{255, 0, 0, 255} &&
              At(cut, 5, 4, 0) == Texel{0, 0, 255, 255} &&
              At(cut, 5, 0, 4) == Texel{0, 255, 0, 255} &&
              At(cut, 5, 4, 5) == Texel{255, 255, 255, 255},
          "5x6 cuts the right and the bottom blocks");
    const Bytes small = Decode(four, 2, 1, S3tcFormat::kDxt1Rgb);
    Check(small.size() == 8 && At(small, 2, 1, 0) == kFourColors[1], "2x1, as in a mipmap");
    Check(Decode(explicit_alpha + four, 1, 1, S3tcFormat::kDxt3) == Bytes{255, 0, 0, 0},
          "1x1 with alpha");

    printf("sizes that do not fit\n");
    const auto refused = [](const Bytes& data, std::size_t size, int width, int height,
                            S3tcFormat format) {
        Bytes out(4, 1);
        return !DecodeS3tc(data.data(), size, width, height, format, out) && out.empty();
    };
    const Bytes room(64, 0);
    bool short_ones = true;
    for (const S3tcFormat format : {S3tcFormat::kDxt1Rgb, S3tcFormat::kDxt1Rgba}) {
        short_ones = short_ones && refused(room, 7, 4, 4, format) && refused(room, 31, 5, 5, format);
    }
    for (const S3tcFormat format : {S3tcFormat::kDxt3, S3tcFormat::kDxt5}) {
        short_ones = short_ones && refused(room, 15, 1, 1, format) && refused(room, 63, 8, 8, format);
    }
    Check(short_ones, "one byte short, in every format");
    Check(refused(room, 0, 4, 4, S3tcFormat::kDxt1Rgb), "no bytes");
    Check(refused(room, 64, 0, 4, S3tcFormat::kDxt1Rgb) &&
              refused(room, 64, 4, 0, S3tcFormat::kDxt1Rgb) &&
              refused(room, 64, -4, 4, S3tcFormat::kDxt1Rgb) &&
              refused(room, 64, 4, -4, S3tcFormat::kDxt1Rgb),
          "a side of zero or less");
    Check(refused(room, 64, INT_MAX, INT_MAX, S3tcFormat::kDxt5), "the largest sides");
    Bytes out(4, 1);
    Check(!DecodeS3tc(nullptr, 64, 4, 4, S3tcFormat::kDxt1Rgb, out) && out.empty(), "no data");
}

// A guest that calls the GL imports the way a library does.
class Guest {
public:
    bool Start() {
        if (!arena_.Ok() || !arena_.Map(kReturnTrap, 0x1000) ||
            !arena_.Map(kStack, kStackSize) || !arena_.Map(kData, kDataSize)) {
            return false;
        }
        const std::uint32_t halt = 0xEF000000u;  // svc #0
        memcpy(arena_.Ptr(kReturnTrap), &halt, sizeof(halt));
        machine_.SetReturnTrap(kReturnTrap);
        machine_.SetSp(kStack + kStackSize - 64);
        armbat::RegisterGlesFunctions(registry_);
        std::string error;
        return registry_.Prepare(&error);
    }

    std::uint32_t Call(const char* name, std::initializer_list<std::uint32_t> arguments) {
        return machine_.CallFunction(registry_.Resolve(name), arguments);
    }

    std::uint32_t Put(const Bytes& value) {
        memcpy(arena_.Ptr(kData), value.data(), value.size());
        return kData;
    }

    bool Offers(GLenum format) {
        Call("glGetIntegerv", {GL_NUM_COMPRESSED_TEXTURE_FORMATS, kData});
        int count = 0;
        memcpy(&count, arena_.Ptr(kData), sizeof(count));
        std::vector<GLenum> formats(static_cast<std::size_t>(count));
        Call("glGetIntegerv", {GL_COMPRESSED_TEXTURE_FORMATS, kData});
        memcpy(formats.data(), arena_.Ptr(kData), formats.size() * sizeof(GLenum));
        for (const GLenum offered : formats) {
            if (offered == format) {
                return true;
            }
        }
        return false;
    }

    void Upload(GLenum format, int width, int height, const Bytes& data) {
        Call("glCompressedTexImage2D",
             {GL_TEXTURE_2D, 0, format, static_cast<std::uint32_t>(width),
              static_cast<std::uint32_t>(height), 0, static_cast<std::uint32_t>(data.size()),
              Put(data)});
    }

private:
    armbat::GuestArena arena_;
    armbat::A32Machine machine_{arena_};
    armbat::HleRegistry registry_{machine_, arena_, kStubBase};
};

void Bind() {
    GLuint texture = 0;
    glGenTextures(1, &texture);
    glBindTexture(GL_TEXTURE_2D, texture);
}

// The bound texture, read through a framebuffer.
Bytes Read(int width, int height) {
    GLuint framebuffer = 0;
    GLint texture = 0;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &texture);
    glGenFramebuffers(1, &framebuffer);
    glBindFramebuffer(GL_FRAMEBUFFER, framebuffer);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D,
                           static_cast<GLuint>(texture), 0);
    Bytes pixels(static_cast<std::size_t>(width * height) * 4);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE) {
        glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels.data());
    } else {
        pixels.clear();
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glDeleteFramebuffers(1, &framebuffer);
    return pixels;
}

// Returns false when the device has no context to test with.
bool DriverTests() {
    const EGLDisplay display = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    const EGLint config_attributes[] = {EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_RENDERABLE_TYPE,
                                        EGL_OPENGL_ES3_BIT, EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8,
                                        EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8, EGL_NONE};
    const EGLint surface_attributes[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    const EGLint context_attributes[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    EGLConfig config = nullptr;
    EGLint configs = 0;
    if (!eglInitialize(display, nullptr, nullptr) ||
        !eglChooseConfig(display, config_attributes, &config, 1, &configs) || configs == 0) {
        printf("no EGL config for a pbuffer\n");
        return false;
    }
    const EGLSurface surface = eglCreatePbufferSurface(display, config, surface_attributes);
    const EGLContext context = eglCreateContext(display, config, EGL_NO_CONTEXT, context_attributes);
    if (surface == EGL_NO_SURFACE || context == EGL_NO_CONTEXT ||
        !eglMakeCurrent(display, surface, surface, context)) {
        printf("no GLES 3 context\n");
        return false;
    }
    printf("%s, %s\n", glGetString(GL_RENDERER), glGetString(GL_VERSION));
    Guest guest;
    if (!guest.Start()) {
        printf("the guest does not start\n");
        return false;
    }

    printf("the formats a guest is offered\n");
    Check(!guest.Offers(kDxt1Rgb) && !guest.Offers(kDxt5), "no S3TC by default");
    armbat::SetGuestS3tcTextures(true);
    Check(guest.Offers(kDxt1Rgb) && guest.Offers(kDxt1Rgba) && guest.Offers(kDxt3) &&
              guest.Offers(kDxt5),
          "all four for an archive built for them");

    printf("uploads\n");
    const Bytes four = Color(kRed, kBlue, kAllIndices);
    const Bytes three = Color(kBlue, kRed, kAllIndices);
    const struct {
        GLenum format;
        S3tcFormat decoded;
        Bytes data;
        const char* name;
    } kCases[] = {
        {kDxt1Rgb, S3tcFormat::kDxt1Rgb, three, "DXT1 RGB"},
        {kDxt1Rgba, S3tcFormat::kDxt1Rgba, three, "DXT1 RGBA"},
        {kDxt3, S3tcFormat::kDxt3, Little(0xfedcba9876543210, 8) + four, "DXT3"},
        {kDxt5, S3tcFormat::kDxt5, Dxt5Alpha(255, 0) + four, "DXT5"},
    };
    for (const auto& one : kCases) {
        Bind();
        guest.Upload(one.format, 4, 4, one.data);
        Check(Read(4, 4) == Decode(one.data, 4, 4, one.decoded), one.name);
    }
    Bind();
    guest.Call("glPixelStorei", {GL_UNPACK_ROW_LENGTH, 32});
    guest.Call("glPixelStorei", {GL_UNPACK_ALIGNMENT, 8});
    guest.Upload(kDxt1Rgb, 3, 3, four);
    Check(Read(3, 3) == Decode(four, 3, 3, S3tcFormat::kDxt1Rgb),
          "3x3, whatever the guest's unpack state is");
    guest.Call("glPixelStorei", {GL_UNPACK_ROW_LENGTH, 0});
    guest.Call("glPixelStorei", {GL_UNPACK_ALIGNMENT, 4});

    printf("an update of one block\n");
    const Bytes red = Color(kRed, 0, 0);
    Bind();
    guest.Upload(kDxt1Rgb, 8, 8, red + red + red + red);
    guest.Call("glCompressedTexSubImage2D",
               {GL_TEXTURE_2D, 0, 4, 4, 4, 4, kDxt1Rgb, 8, guest.Put(Color(kBlue, 0, 0))});
    const Bytes updated = Read(8, 8);
    Check(At(updated, 8, 4, 4) == Texel{0, 0, 255, 255} &&
              At(updated, 8, 7, 7) == Texel{0, 0, 255, 255},
          "changes that block");
    Check(At(updated, 8, 3, 4) == Texel{255, 0, 0, 255} &&
              At(updated, 8, 4, 3) == Texel{255, 0, 0, 255},
          "and not the ones next to it");

    printf("an update of reserved storage\n");
    const Bytes etc1_blue = {0, 0, 0xff, 0, 0, 0, 0, 0};
    for (const char* storage : {"glTexStorage2D", "glTexStorage2DEXT"}) {
        Bind();
        guest.Call(storage, {GL_TEXTURE_2D, 1, kDxt1Rgb, 4, 4});
        guest.Call("glCompressedTexSubImage2D",
                   {GL_TEXTURE_2D, 0, 0, 0, 4, 4, kDxt1Rgb, 8, guest.Put(four)});
        const bool s3tc = Rows(Read(4, 4), kFourColors);
        Bind();
        guest.Call(storage, {GL_TEXTURE_2D, 1, kEtc1, 4, 4});
        guest.Call("glCompressedTexSubImage2D",
                   {GL_TEXTURE_2D, 0, 0, 0, 4, 4, kEtc1, 8, guest.Put(etc1_blue)});
        Check(s3tc && At(Read(4, 4), 4, 3, 3) == Texel{2, 2, 255, 255}, storage);
    }

    printf("an upload from a pixel unpack buffer\n");
    GLuint buffer = 0;
    glGenBuffers(1, &buffer);
    const Bytes stored = red + four;
    guest.Call("glBindBuffer", {GL_PIXEL_UNPACK_BUFFER, buffer});
    guest.Call("glBufferData", {GL_PIXEL_UNPACK_BUFFER, static_cast<std::uint32_t>(stored.size()),
                                guest.Put(stored), GL_STATIC_DRAW});
    Bind();
    guest.Call("glCompressedTexImage2D", {GL_TEXTURE_2D, 0, kDxt1Rgb, 4, 4, 0, 8, 8});
    guest.Call("glBindBuffer", {GL_PIXEL_UNPACK_BUFFER, 0});
    Check(Rows(Read(4, 4), kFourColors), "reads at the offset into it");
    Check(glGetError() == GL_NO_ERROR, "no GL error is left by any of them");

    printf("an upload with too few bytes\n");
    Bind();
    guest.Upload(kDxt1Rgb, 4, 4, red);
    guest.Upload(kDxt1Rgb, 8, 8, four);
    Check(At(Read(4, 4), 4, 3, 3) == Texel{255, 0, 0, 255}, "leaves the texture as it was");
    return true;
}

}  // namespace

int main() {
    DecoderTests();
    if (!DriverTests()) {
        return 2;
    }
    printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
