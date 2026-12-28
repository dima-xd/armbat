#include "armbat/image_enhance.h"

#include <dlfcn.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <unordered_map>

#include "armbat/log.h"
#include "armbat/perf_stats.h"
#include "smaa_tables.h"

// What this file is for is in the header. The mechanics worth knowing before
// changing anything here:
//
//   * the guest's framebuffer 0 becomes an offscreen target, so every draw the
//     guest makes lands somewhere we can read as a texture without a copy;
//   * at the swap the target is drawn into the real backbuffer with a
//     full-screen triangle: one fragment shader over the frame for sharpening,
//     three for SMAA (edge mask, blend weights, blend), and nothing else;
//   * the guest's GL state is captured and put back around both, because the
//     guest believes it owns the context and will not notice a call it did not
//     make. Only state this file touches is saved: a superset would cost more
//     queries per frame than the pass itself;
//   * when the setting is off, no EGL or GL call is made at all. The path is
//     exactly the one the container had before this module existed.

namespace armbat::image {
namespace {

// GL ES 2.0 constants. The header of the platform's GLES library is not on the
// include path of this translation unit (the rest of the runtime resolves entry
// points through dlsym and never includes a GL header), so the handful of
// values used here are named instead.
constexpr unsigned kFramebuffer = 0x8d40;
constexpr unsigned kRenderbuffer = 0x8d41;
constexpr unsigned kTexture2D = 0x0de1;
constexpr unsigned kRgba = 0x1908;
constexpr unsigned kLuminance = 0x1909;
constexpr unsigned kLuminanceAlpha = 0x190a;
constexpr unsigned kUnsignedByte = 0x1401;
constexpr unsigned kFloat = 0x1406;
constexpr unsigned kLinear = 0x2601;
constexpr unsigned kClampToEdge = 0x812f;
constexpr unsigned kTextureMinFilter = 0x2801;
constexpr unsigned kTextureMagFilter = 0x2800;
constexpr unsigned kTextureWrapS = 0x2802;
constexpr unsigned kTextureWrapT = 0x2803;
constexpr unsigned kColorAttachment0 = 0x8ce0;
constexpr unsigned kDepthAttachment = 0x8d00;
constexpr unsigned kStencilAttachment = 0x8d20;
constexpr unsigned kDepthComponent16 = 0x81a5;
constexpr unsigned kDepthComponent24Oes = 0x81a6;
constexpr unsigned kStencilIndex8 = 0x8d48;
constexpr unsigned kDepth24Stencil8Oes = 0x88f0;
constexpr unsigned kExtensions = 0x1f03;
constexpr unsigned kVersionString = 0x1f02;
constexpr unsigned kFramebufferComplete = 0x8cd5;
constexpr unsigned kVertexShader = 0x8b31;
constexpr unsigned kFragmentShader = 0x8b30;
constexpr unsigned kCompileStatus = 0x8b81;
constexpr unsigned kLinkStatus = 0x8b82;
constexpr unsigned kTexture0 = 0x84c0;
constexpr unsigned kTexture1 = 0x84c1;
constexpr unsigned kTexture2 = 0x84c2;
constexpr unsigned kActiveTexture = 0x84e0;
constexpr unsigned kTextureBinding2D = 0x8069;
constexpr unsigned kArrayBuffer = 0x8892;
constexpr unsigned kStaticDraw = 0x88e4;
constexpr unsigned kArrayBufferBinding = 0x8894;
constexpr unsigned kElementArrayBuffer = 0x8893;
// The query enum is not the target enum: asking for GL_ELEMENT_ARRAY_BUFFER
// instead of GL_ELEMENT_ARRAY_BUFFER_BINDING raises GL_INVALID_ENUM and leaves
// the out-parameter untouched, so the snapshot records zero and the restore
// unbinds the guest's index buffer.
constexpr unsigned kElementArrayBufferBinding = 0x8895;
constexpr unsigned kRenderbufferBinding = 0x8ca7;
constexpr unsigned kFramebufferBinding = 0x8ca6;
constexpr unsigned kCurrentProgram = 0x8b8d;
constexpr unsigned kViewport = 0x0ba2;
constexpr unsigned kScissorBox = 0x0c10;
constexpr unsigned kColorWritemask = 0x0c23;
constexpr unsigned kTriangles = 0x0004;
constexpr unsigned kBlend = 0x0be2;
constexpr unsigned kDepthTest = 0x0b71;
constexpr unsigned kCullFace = 0x0b44;
constexpr unsigned kStencilTest = 0x0b90;
constexpr unsigned kScissorTest = 0x0c11;
constexpr unsigned kVertexAttribArrayEnabled = 0x8622;
constexpr unsigned kVertexAttribArraySize = 0x8623;
constexpr unsigned kVertexAttribArrayType = 0x8625;
constexpr unsigned kVertexAttribArrayStride = 0x8624;
constexpr unsigned kVertexAttribArrayNormalized = 0x886a;
constexpr unsigned kVertexAttribArrayPointer = 0x8645;
constexpr unsigned kVertexAttribArrayBufferBinding = 0x889f;

constexpr int kEglWidth = 0x3057;
constexpr int kEglHeight = 0x3056;
constexpr int kEglDepthSize = 0x3025;
constexpr int kEglStencilSize = 0x3026;
constexpr int kEglSampleBuffers = 0x3032;

// AMD's CAS weight. 0.5 keeps an edge crisp without the halo a higher value
// puts around text and thin geometry, which is what most of a menu is.
constexpr float kSharpness = 0.5f;
constexpr float kPeak = -1.0f / (8.0f - 3.0f * kSharpness);

const char* const kCopyFragmentSource =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_frame;\n"
    "void main() {\n"
    "    gl_FragColor = texture2D(u_frame, v_uv);\n"
    "}\n";

const char* const kVertexSource =
    "attribute vec2 a_pos;\n"
    "varying vec2 v_uv;\n"
    "void main() {\n"
    "    v_uv = a_pos * 0.5 + 0.5;\n"
    "    gl_Position = vec4(a_pos, 0.0, 1.0);\n"
    "}\n";

// FidelityFX CAS (MIT). One tap in the middle and four around it; the amplitude
// of the correction falls off where the neighbourhood is already flat and is
// largest on a soft edge, which is exactly where the stretch to the panel costs
// detail. The weights are per channel, so a saturated edge is not sharpened by
// the brightness of an unrelated channel.
const char* const kFragmentSource =
    "precision mediump float;\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_frame;\n"
    "uniform vec2 u_texel;\n"
    "uniform float u_peak;\n"
    "void main() {\n"
    "    vec4 c = texture2D(u_frame, v_uv);\n"
    "    vec3 n = texture2D(u_frame, v_uv + vec2(0.0, -u_texel.y)).rgb;\n"
    "    vec3 s = texture2D(u_frame, v_uv + vec2(0.0, u_texel.y)).rgb;\n"
    "    vec3 w = texture2D(u_frame, v_uv + vec2(-u_texel.x, 0.0)).rgb;\n"
    "    vec3 e = texture2D(u_frame, v_uv + vec2(u_texel.x, 0.0)).rgb;\n"
    "    vec3 mn = min(min(min(n, s), min(w, e)), c.rgb);\n"
    "    vec3 mx = max(max(max(n, s), max(w, e)), c.rgb);\n"
    "    vec3 limit = min(mn, vec3(1.0) - mx);\n"
    "    vec3 amp = sqrt(max(limit, vec3(0.0)) / max(mx, vec3(1.0 / 255.0)));\n"
    "    vec3 weight = amp * u_peak;\n"
    "    vec3 sum = weight * (n + s + w + e) + c.rgb;\n"
    "    gl_FragColor = vec4(clamp(sum / (vec3(1.0) + 4.0 * weight), 0.0, 1.0), 1.0);\n"
    "}\n";

// xBRZ freescale corner blend (Hyllian MIT; xBRZ GPL-3.0 with MAME exception;
// full notices in NOTICE). One pass over the frame at the guest's resolution.
const char* const kXbrzSource =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_frame;\n"
    "uniform vec2 u_texel;\n"
    "uniform vec2 u_source;\n"
    "uniform vec2 u_output;\n"
    "const float kLuminanceWeight = 1.0;\n"
    "const float kEqualColorTolerance = 30.0 / 255.0;\n"
    "const float kSteepDirectionThreshold = 2.2;\n"
    "const float kDominantDirectionThreshold = 3.6;\n"
    "const int kBlendNone = 0;\n"
    "const int kBlendNormal = 1;\n"
    "const int kBlendDominant = 2;\n"
    "float DistYCbCr(vec3 pixA, vec3 pixB) {\n"
    "    const vec3 w = vec3(0.2627, 0.6780, 0.0593);\n"
    "    const float scaleB = 0.5 / (1.0 - w.b);\n"
    "    const float scaleR = 0.5 / (1.0 - w.r);\n"
    "    vec3 diff = pixA - pixB;\n"
    "    float Y = dot(diff, w);\n"
    "    float Cb = scaleB * (diff.b - Y);\n"
    "    float Cr = scaleR * (diff.r - Y);\n"
    "    float Yw = kLuminanceWeight * Y;\n"
    "    return sqrt(Yw * Yw + Cb * Cb + Cr * Cr);\n"
    "}\n"
    "bool IsPixEqual(vec3 pixA, vec3 pixB) {\n"
    "    return DistYCbCr(pixA, pixB) < kEqualColorTolerance;\n"
    "}\n"
    "bool NotEqual(vec3 a, vec3 b) {\n"
    "    return a.r != b.r || a.g != b.g || a.b != b.b;\n"
    "}\n"
    "float LeftRatio(vec2 center, vec2 origin, vec2 direction, vec2 scale) {\n"
    "    vec2 P0 = center - origin;\n"
    "    vec2 proj = direction * (dot(P0, direction) / dot(direction, direction));\n"
    "    vec2 distv = P0 - proj;\n"
    "    vec2 orth = vec2(-direction.y, direction.x);\n"
    "    float side = sign(dot(P0, orth));\n"
    "    float v = side * length(distv * scale);\n"
    "    return smoothstep(-sqrt(2.0) / 2.0, sqrt(2.0) / 2.0, v);\n"
    "}\n"
    "#define P(x, y) texture2D(u_frame, coord + u_texel * vec2(x, y)).rgb\n"
    "void main() {\n"
    "    vec2 scale = u_output * u_texel;\n"
    "    vec2 pos = fract(v_uv * u_source) - vec2(0.5, 0.5);\n"
    "    vec2 coord = v_uv - pos * u_texel;\n"
    "    vec3 A = P(-1.0, -1.0);\n"
    "    vec3 B = P(0.0, -1.0);\n"
    "    vec3 C = P(1.0, -1.0);\n"
    "    vec3 D = P(-1.0, 0.0);\n"
    "    vec3 E = P(0.0, 0.0);\n"
    "    vec3 F = P(1.0, 0.0);\n"
    "    vec3 G = P(-1.0, 1.0);\n"
    "    vec3 H = P(0.0, 1.0);\n"
    "    vec3 I = P(1.0, 1.0);\n"
    "    int blendZ = kBlendNone;\n"
    "    int blendW = kBlendNone;\n"
    "    int blendY = kBlendNone;\n"
    "    int blendX = kBlendNone;\n"
    "    if (!((IsPixEqual(E, F) && IsPixEqual(H, I)) ||\n"
    "          (IsPixEqual(E, H) && IsPixEqual(F, I)))) {\n"
    "        float dist_H_F = DistYCbCr(G, E) + DistYCbCr(E, C) +\n"
    "                         DistYCbCr(P(0.0, 2.0), I) + DistYCbCr(I, P(2.0, 0.0)) +\n"
    "                         (4.0 * DistYCbCr(H, F));\n"
    "        float dist_E_I = DistYCbCr(D, H) + DistYCbCr(H, P(1.0, 2.0)) +\n"
    "                         DistYCbCr(B, F) + DistYCbCr(F, P(2.0, 1.0)) +\n"
    "                         (4.0 * DistYCbCr(E, I));\n"
    "        bool dominant = (kDominantDirectionThreshold * dist_H_F) < dist_E_I;\n"
    "        blendZ = ((dist_H_F < dist_E_I) && NotEqual(E, F) && NotEqual(E, H))\n"
    "                     ? (dominant ? kBlendDominant : kBlendNormal) : kBlendNone;\n"
    "    }\n"
    "    if (!((IsPixEqual(D, E) && IsPixEqual(G, H)) ||\n"
    "          (IsPixEqual(D, G) && IsPixEqual(E, H)))) {\n"
    "        float dist_G_E = DistYCbCr(P(-2.0, 1.0), D) + DistYCbCr(D, B) +\n"
    "                         DistYCbCr(P(-1.0, 2.0), H) + DistYCbCr(H, F) +\n"
    "                         (4.0 * DistYCbCr(G, E));\n"
    "        float dist_D_H = DistYCbCr(P(-2.0, 0.0), G) + DistYCbCr(G, P(0.0, 2.0)) +\n"
    "                         DistYCbCr(A, E) + DistYCbCr(E, I) +\n"
    "                         (4.0 * DistYCbCr(D, H));\n"
    "        bool dominant = (kDominantDirectionThreshold * dist_D_H) < dist_G_E;\n"
    "        blendW = ((dist_G_E > dist_D_H) && NotEqual(E, D) && NotEqual(E, H))\n"
    "                     ? (dominant ? kBlendDominant : kBlendNormal) : kBlendNone;\n"
    "    }\n"
    "    if (!((IsPixEqual(B, C) && IsPixEqual(E, F)) ||\n"
    "          (IsPixEqual(B, E) && IsPixEqual(C, F)))) {\n"
    "        float dist_E_C = DistYCbCr(D, B) + DistYCbCr(B, P(1.0, -2.0)) +\n"
    "                         DistYCbCr(H, F) + DistYCbCr(F, P(2.0, -1.0)) +\n"
    "                         (4.0 * DistYCbCr(E, C));\n"
    "        float dist_B_F = DistYCbCr(A, E) + DistYCbCr(E, I) +\n"
    "                         DistYCbCr(P(0.0, -2.0), C) + DistYCbCr(C, P(2.0, 0.0)) +\n"
    "                         (4.0 * DistYCbCr(B, F));\n"
    "        bool dominant = (kDominantDirectionThreshold * dist_B_F) < dist_E_C;\n"
    "        blendY = ((dist_E_C > dist_B_F) && NotEqual(E, B) && NotEqual(E, F))\n"
    "                     ? (dominant ? kBlendDominant : kBlendNormal) : kBlendNone;\n"
    "    }\n"
    "    if (!((IsPixEqual(A, B) && IsPixEqual(D, E)) ||\n"
    "          (IsPixEqual(A, D) && IsPixEqual(B, E)))) {\n"
    "        float dist_D_B = DistYCbCr(P(-2.0, 0.0), A) + DistYCbCr(A, P(0.0, -2.0)) +\n"
    "                         DistYCbCr(G, E) + DistYCbCr(E, C) +\n"
    "                         (4.0 * DistYCbCr(D, B));\n"
    "        float dist_A_E = DistYCbCr(P(-2.0, -1.0), D) + DistYCbCr(D, H) +\n"
    "                         DistYCbCr(P(-1.0, -2.0), B) + DistYCbCr(B, F) +\n"
    "                         (4.0 * DistYCbCr(A, E));\n"
    "        bool dominant = (kDominantDirectionThreshold * dist_D_B) < dist_A_E;\n"
    "        blendX = ((dist_D_B < dist_A_E) && NotEqual(E, D) && NotEqual(E, B))\n"
    "                     ? (dominant ? kBlendDominant : kBlendNormal) : kBlendNone;\n"
    "    }\n"
    "    vec3 res = E;\n"
    "    if (blendZ != kBlendNone) {\n"
    "        float dist_F_G = DistYCbCr(F, G);\n"
    "        float dist_H_C = DistYCbCr(H, C);\n"
    "        bool doLineBlend = (blendZ == kBlendDominant ||\n"
    "            !((blendY != kBlendNone && !IsPixEqual(E, G)) ||\n"
    "              (blendW != kBlendNone && !IsPixEqual(E, C)) ||\n"
    "              (IsPixEqual(G, H) && IsPixEqual(H, I) && IsPixEqual(I, F) &&\n"
    "               IsPixEqual(F, C) && !IsPixEqual(E, I))));\n"
    "        vec2 origin = vec2(0.0, 1.0 / sqrt(2.0));\n"
    "        vec2 direction = vec2(1.0, -1.0);\n"
    "        if (doLineBlend) {\n"
    "            bool shallow = (kSteepDirectionThreshold * dist_F_G <= dist_H_C) &&\n"
    "                           NotEqual(E, G) && NotEqual(D, G);\n"
    "            bool steep = (kSteepDirectionThreshold * dist_H_C <= dist_F_G) &&\n"
    "                         NotEqual(E, C) && NotEqual(B, C);\n"
    "            origin = shallow ? vec2(0.0, 0.25) : vec2(0.0, 0.5);\n"
    "            direction.x += shallow ? 1.0 : 0.0;\n"
    "            direction.y -= steep ? 1.0 : 0.0;\n"
    "        }\n"
    "        vec3 blendPix = mix(H, F, step(DistYCbCr(E, F), DistYCbCr(E, H)));\n"
    "        res = mix(res, blendPix, LeftRatio(pos, origin, direction, scale));\n"
    "    }\n"
    "    if (blendW != kBlendNone) {\n"
    "        float dist_H_A = DistYCbCr(H, A);\n"
    "        float dist_D_I = DistYCbCr(D, I);\n"
    "        bool doLineBlend = (blendW == kBlendDominant ||\n"
    "            !((blendZ != kBlendNone && !IsPixEqual(E, A)) ||\n"
    "              (blendX != kBlendNone && !IsPixEqual(E, I)) ||\n"
    "              (IsPixEqual(A, D) && IsPixEqual(D, G) && IsPixEqual(G, H) &&\n"
    "               IsPixEqual(H, I) && !IsPixEqual(E, G))));\n"
    "        vec2 origin = vec2(-1.0 / sqrt(2.0), 0.0);\n"
    "        vec2 direction = vec2(1.0, 1.0);\n"
    "        if (doLineBlend) {\n"
    "            bool shallow = (kSteepDirectionThreshold * dist_H_A <= dist_D_I) &&\n"
    "                           NotEqual(E, A) && NotEqual(B, A);\n"
    "            bool steep = (kSteepDirectionThreshold * dist_D_I <= dist_H_A) &&\n"
    "                         NotEqual(E, I) && NotEqual(F, I);\n"
    "            origin = shallow ? vec2(-0.25, 0.0) : vec2(-0.5, 0.0);\n"
    "            direction.y += shallow ? 1.0 : 0.0;\n"
    "            direction.x += steep ? 1.0 : 0.0;\n"
    "        }\n"
    "        vec3 blendPix = mix(H, D, step(DistYCbCr(E, D), DistYCbCr(E, H)));\n"
    "        res = mix(res, blendPix, LeftRatio(pos, origin, direction, scale));\n"
    "    }\n"
    "    if (blendY != kBlendNone) {\n"
    "        float dist_B_I = DistYCbCr(B, I);\n"
    "        float dist_F_A = DistYCbCr(F, A);\n"
    "        bool doLineBlend = (blendY == kBlendDominant ||\n"
    "            !((blendX != kBlendNone && !IsPixEqual(E, I)) ||\n"
    "              (blendZ != kBlendNone && !IsPixEqual(E, A)) ||\n"
    "              (IsPixEqual(I, F) && IsPixEqual(F, C) && IsPixEqual(C, B) &&\n"
    "               IsPixEqual(B, A) && !IsPixEqual(E, C))));\n"
    "        vec2 origin = vec2(1.0 / sqrt(2.0), 0.0);\n"
    "        vec2 direction = vec2(-1.0, -1.0);\n"
    "        if (doLineBlend) {\n"
    "            bool shallow = (kSteepDirectionThreshold * dist_B_I <= dist_F_A) &&\n"
    "                           NotEqual(E, I) && NotEqual(H, I);\n"
    "            bool steep = (kSteepDirectionThreshold * dist_F_A <= dist_B_I) &&\n"
    "                         NotEqual(E, A) && NotEqual(D, A);\n"
    "            origin = shallow ? vec2(0.25, 0.0) : vec2(0.5, 0.0);\n"
    "            direction.y -= shallow ? 1.0 : 0.0;\n"
    "            direction.x -= steep ? 1.0 : 0.0;\n"
    "        }\n"
    "        vec3 blendPix = mix(F, B, step(DistYCbCr(E, B), DistYCbCr(E, F)));\n"
    "        res = mix(res, blendPix, LeftRatio(pos, origin, direction, scale));\n"
    "    }\n"
    "    if (blendX != kBlendNone) {\n"
    "        float dist_D_C = DistYCbCr(D, C);\n"
    "        float dist_B_G = DistYCbCr(B, G);\n"
    "        bool doLineBlend = (blendX == kBlendDominant ||\n"
    "            !((blendW != kBlendNone && !IsPixEqual(E, C)) ||\n"
    "              (blendY != kBlendNone && !IsPixEqual(E, G)) ||\n"
    "              (IsPixEqual(C, B) && IsPixEqual(B, A) && IsPixEqual(A, D) &&\n"
    "               IsPixEqual(D, G) && !IsPixEqual(E, A))));\n"
    "        vec2 origin = vec2(0.0, -1.0 / sqrt(2.0));\n"
    "        vec2 direction = vec2(-1.0, 1.0);\n"
    "        if (doLineBlend) {\n"
    "            bool shallow = (kSteepDirectionThreshold * dist_D_C <= dist_B_G) &&\n"
    "                           NotEqual(E, C) && NotEqual(F, C);\n"
    "            bool steep = (kSteepDirectionThreshold * dist_B_G <= dist_D_C) &&\n"
    "                         NotEqual(E, G) && NotEqual(H, G);\n"
    "            origin = shallow ? vec2(0.0, -0.25) : vec2(0.0, -0.5);\n"
    "            direction.x -= shallow ? 1.0 : 0.0;\n"
    "            direction.y += steep ? 1.0 : 0.0;\n"
    "        }\n"
    "        vec3 blendPix = mix(D, B, step(DistYCbCr(E, B), DistYCbCr(E, D)));\n"
    "        res = mix(res, blendPix, LeftRatio(pos, origin, direction, scale));\n"
    "    }\n"
    "    gl_FragColor = vec4(res, 1.0);\n"
    "}\n";

// --- SMAA 1x (MIT, Jorge Jimenez et al.) ---------------------------------
//
// Three passes between the guest's frame and the panel: the first writes a
// mask of the pixels that sit on an edge, the second turns that mask into
// per-pixel blend weights, the third blends the pixels the weights point at.
// The result depends on the finished frame only, so the same path cleans up a
// hard-edged 2D menu and a rasterised 3D scene, whatever the guest's engine is
// doing inside.
//
// The tables are the ones the article ships, unchanged. Only the shaders are
// rewritten: GLSL ES 1.00 has no loops with a computed bound, no round(), no
// texel-offset sampling and no implicit conversions. The reference computes
// its sample offsets in the vertex shader; here they are a handful of adds per
// fragment, because the same triangle serves every pass.

const char* const kSmaaEdgesSource =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_frame;\n"
    "uniform vec2 u_texel;\n"
    "uniform float u_threshold;\n"
    "const vec3 kLuma = vec3(0.2126, 0.7152, 0.0722);\n"
    "float Luma(vec2 uv) { return dot(texture2D(u_frame, uv).rgb, kLuma); }\n"
    "void main() {\n"
    "    float l = Luma(v_uv);\n"
    "    float lLeft = Luma(v_uv - vec2(u_texel.x, 0.0));\n"
    "    float lTop = Luma(v_uv - vec2(0.0, u_texel.y));\n"
    "    vec2 delta = abs(vec2(l - lLeft, l - lTop));\n"
    "    vec2 edges = step(vec2(u_threshold), delta);\n"
    // Most of a frame is not on an edge, and such a pixel costs one tap
    // instead of six.
    "    if (edges.x + edges.y > 0.0) {\n"
    "        float lRight = Luma(v_uv + vec2(u_texel.x, 0.0));\n"
    "        float lBottom = Luma(v_uv + vec2(0.0, u_texel.y));\n"
    "        float lLeftLeft = Luma(v_uv - vec2(2.0 * u_texel.x, 0.0));\n"
    "        float lTopTop = Luma(v_uv - vec2(0.0, 2.0 * u_texel.y));\n"
    "        vec2 near = abs(vec2(l - lRight, l - lBottom));\n"
    "        vec2 far = abs(vec2(lLeft - lLeftLeft, lTop - lTopTop));\n"
    "        vec2 maxDelta = max(max(delta, near), far);\n"
    "        float finalDelta = max(maxDelta.x, maxDelta.y);\n"
    // Local contrast adaptation: an edge is kept only where it stands out
    // from the pixels around it, which stops a flat gradient from being read
    // as geometry.
    "        edges *= step(vec2(finalDelta), 2.0 * delta);\n"
    "    }\n"
    "    gl_FragColor = vec4(edges, 0.0, 1.0);\n"
    "}\n";

const char* const kSmaaWeightsSource =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_edges;\n"
    "uniform sampler2D u_area;\n"
    "uniform sampler2D u_search;\n"
    "uniform vec2 u_texel;\n"
    "const float kMaxSteps = 16.0;\n"
    "const vec2 kAreaPixel = vec2(1.0 / 160.0, 1.0 / 560.0);\n"
    "const float kAreaSubtex = 1.0 / 7.0;\n"
    "const vec2 kSearchSize = vec2(66.0, 33.0);\n"
    "const vec2 kSearchPacked = vec2(64.0, 16.0);\n"
    "const float kCornerRounding = 0.25;\n"
    "const float kDiagThreshold = 0.8281;\n"
    "vec2 Edges(vec2 uv) { return texture2D(u_edges, uv).rg; }\n"
    "vec2 Round2(vec2 v) { return floor(v + 0.5); }\n"
    "float Round1(float v) { return floor(v + 0.5); }\n"
    // The search texture holds the length of the best run of matching pixels
    // for every pair of end-point flags, packed 64x16; the coordinates are the
    // ones the article's HLSL uses, clamp-to-edge included.
    "float SearchLength(vec2 e, float offset) {\n"
    "    vec2 scale = kSearchSize * vec2(0.5, -1.0) + vec2(-1.0, 1.0);\n"
    "    vec2 bias = kSearchSize * vec2(offset, 1.0) + vec2(0.5, -0.5);\n"
    "    return texture2D(u_search, scale * e / kSearchPacked + bias / kSearchPacked).r;\n"
    "}\n"
    // Walks along the edge until the mask ends or the frame does. The loops
    // have a fixed count with a break because ES 1.00 requires it; 17 is the
    // worst case the reference can take (2 texels per step, 32 steps of room).
    "float SearchXLeft(vec2 uv, float end) {\n"
    "    vec2 e = vec2(0.0, 1.0);\n"
    "    for (int i = 0; i < 17; ++i) {\n"
    "        if (!(uv.x > end && e.y > kDiagThreshold && e.x == 0.0)) break;\n"
    "        e = Edges(uv);\n"
    "        uv -= vec2(2.0 * u_texel.x, 0.0);\n"
    "    }\n"
    "    float offset = -(255.0 / 127.0) * SearchLength(e, 0.0) + 3.25;\n"
    "    return u_texel.x * offset + uv.x;\n"
    "}\n"
    "float SearchXRight(vec2 uv, float end) {\n"
    "    vec2 e = vec2(0.0, 1.0);\n"
    "    for (int i = 0; i < 17; ++i) {\n"
    "        if (!(uv.x < end && e.y > kDiagThreshold && e.x == 0.0)) break;\n"
    "        e = Edges(uv);\n"
    "        uv += vec2(2.0 * u_texel.x, 0.0);\n"
    "    }\n"
    "    float offset = -(255.0 / 127.0) * SearchLength(e, 0.5) + 3.25;\n"
    "    return -u_texel.x * offset + uv.x;\n"
    "}\n"
    "float SearchYUp(vec2 uv, float end) {\n"
    "    vec2 e = vec2(1.0, 0.0);\n"
    "    for (int i = 0; i < 17; ++i) {\n"
    "        if (!(uv.y > end && e.x > kDiagThreshold && e.y == 0.0)) break;\n"
    "        e = Edges(uv);\n"
    "        uv -= vec2(0.0, 2.0 * u_texel.y);\n"
    "    }\n"
    "    float offset = -(255.0 / 127.0) * SearchLength(e.yx, 0.0) + 3.25;\n"
    "    return u_texel.y * offset + uv.y;\n"
    "}\n"
    "float SearchYDown(vec2 uv, float end) {\n"
    "    vec2 e = vec2(1.0, 0.0);\n"
    "    for (int i = 0; i < 17; ++i) {\n"
    "        if (!(uv.y < end && e.x > kDiagThreshold && e.y == 0.0)) break;\n"
    "        e = Edges(uv);\n"
    "        uv += vec2(0.0, 2.0 * u_texel.y);\n"
    "    }\n"
    "    float offset = -(255.0 / 127.0) * SearchLength(e.yx, 0.5) + 3.25;\n"
    "    return -u_texel.y * offset + uv.y;\n"
    "}\n"
    // The diagonal search packs two end points into one texel, which is why
    // the mask is read at a quarter-texel offset and decoded before use.
    "vec2 DecodeDiag(vec2 e) {\n"
    "    e.x = e.x * abs(5.0 * e.x - 3.75);\n"
    "    return floor(e + 0.5);\n"
    "}\n"
    "vec2 SearchDiag1(vec2 uv, vec2 dir) {\n"
    "    vec2 coord = uv;\n"
    "    float z = -1.0;\n"
    "    float w = 1.0;\n"
    "    for (int i = 0; i < 8; ++i) {\n"
    "        if (!(z < 7.0 && w > 0.9)) break;\n"
    "        coord += dir * u_texel;\n"
    "        z += 1.0;\n"
    "        w = dot(Edges(coord), vec2(0.5, 0.5));\n"
    "    }\n"
    "    return vec2(z, w);\n"
    "}\n"
    "vec2 SearchDiag2(vec2 uv, vec2 dir) {\n"
    "    vec2 coord = uv + vec2(0.25 * u_texel.x, 0.0);\n"
    "    float z = -1.0;\n"
    "    float w = 1.0;\n"
    "    for (int i = 0; i < 8; ++i) {\n"
    "        if (!(z < 7.0 && w > 0.9)) break;\n"
    "        coord += dir * u_texel;\n"
    "        z += 1.0;\n"
    "        w = dot(DecodeDiag(Edges(coord)), vec2(0.5, 0.5));\n"
    "    }\n"
    "    return vec2(z, w);\n"
    "}\n"
    "vec2 Area(vec2 dist, float e1, float e2, float offset) {\n"
    "    vec2 uv = 16.0 * Round2(4.0 * vec2(e1, e2)) + dist;\n"
    "    uv = kAreaPixel * uv + 0.5 * kAreaPixel;\n"
    "    uv.y = kAreaSubtex * offset + uv.y;\n"
    "    return texture2D(u_area, uv).ra;\n"
    "}\n"
    "vec2 AreaDiag(vec2 dist, vec2 e, float offset) {\n"
    "    vec2 uv = 20.0 * e + dist;\n"
    "    uv = kAreaPixel * uv + 0.5 * kAreaPixel;\n"
    "    uv.x += 0.5;\n"
    "    uv.y += kAreaSubtex * offset;\n"
    "    return texture2D(u_area, uv).ra;\n"
    "}\n"
    "vec2 DiagWeights(vec2 uv, vec2 e) {\n"
    "    vec2 weights = vec2(0.0);\n"
    "    vec4 d = vec4(0.0);\n"
    "    vec2 end = vec2(0.0);\n"
    "    if (e.x > 0.0) {\n"
    "        end = SearchDiag1(uv, vec2(-1.0, 1.0));\n"
    "        d.x = end.x + step(0.9, end.y);\n"
    "        d.z = end.y;\n"
    "    }\n"
    "    end = SearchDiag1(uv, vec2(1.0, -1.0));\n"
    "    d.y = end.x;\n"
    "    d.w = end.y;\n"
    "    if (d.x + d.y > 2.0) {\n"
    "        vec4 coords = vec4(-d.x + 0.25, d.x, d.y, -d.y - 0.25) * u_texel.xyxy + uv.xyxy;\n"
    "        vec4 c;\n"
    "        c.xy = Edges(coords.xy - vec2(u_texel.x, 0.0));\n"
    "        c.zw = Edges(coords.zw + vec2(u_texel.x, 0.0));\n"
    "        vec4 dec = floor(vec4(c.x * abs(5.0 * c.x - 3.75), c.y,\n"
    "                              c.z * abs(5.0 * c.z - 3.75), c.w) + 0.5);\n"
    "        c = vec4(dec.y, dec.x, dec.w, dec.z);\n"
    "        vec2 cc = 2.0 * c.xz + c.yw;\n"
    "        cc = mix(cc, vec2(0.0), step(vec2(0.9), d.zw));\n"
    "        weights += AreaDiag(d.xy, cc, 0.0);\n"
    "    }\n"
    "    end = SearchDiag2(uv, vec2(-1.0, -1.0));\n"
    "    d.xz = end;\n"
    "    if (Edges(uv + vec2(u_texel.x, 0.0)).x > 0.0) {\n"
    "        end = SearchDiag2(uv, vec2(1.0, 1.0));\n"
    "        d.y = end.x + step(0.9, end.y);\n"
    "        d.w = end.y;\n"
    "    } else {\n"
    "        d.y = 0.0;\n"
    "        d.w = 0.0;\n"
    "    }\n"
    "    if (d.x + d.y > 2.0) {\n"
    "        vec4 coords = vec4(-d.x, -d.x, d.y, d.y) * u_texel.xyxy + uv.xyxy;\n"
    "        vec4 c;\n"
    "        c.x = Edges(coords.xy - vec2(u_texel.x, 0.0)).y;\n"
    "        c.y = Edges(coords.xy - vec2(0.0, u_texel.y)).x;\n"
    "        c.z = Edges(coords.zw + vec2(u_texel.x, 0.0)).y;\n"
    "        c.w = Edges(coords.zw + vec2(u_texel.x, 0.0)).x;\n"
    "        vec2 cc = 2.0 * c.xz + c.yw;\n"
    "        cc = mix(cc, vec2(0.0), step(vec2(0.9), d.zw));\n"
    "        weights += AreaDiag(d.xy, cc, 0.0).gr;\n"
    "    }\n"
    "    return weights;\n"
    "}\n"
    // A corner is only rounded when the two edges that meet there have the
    // same length; without this a right angle shaves a pixel off the box.
    "vec2 CornerHorizontal(vec2 weights, vec4 tc, vec2 d) {\n"
    "    vec2 leftRight = step(d.xy, d.yx);\n"
    "    float sum = leftRight.x + leftRight.y;\n"
    "    vec2 rounding = vec2(0.0);\n"
    "    if (sum > 0.0) rounding = (1.0 - kCornerRounding) * leftRight / sum;\n"
    "    vec2 factor = vec2(1.0);\n"
    "    factor.x -= rounding.x * Edges(tc.xy + vec2(0.0, u_texel.y)).x;\n"
    "    factor.x -= rounding.y * Edges(tc.zw + u_texel).x;\n"
    "    factor.y -= rounding.x * Edges(tc.xy - vec2(0.0, 2.0 * u_texel.y)).x;\n"
    "    factor.y -= rounding.y * Edges(tc.zw + vec2(u_texel.x, -2.0 * u_texel.y)).x;\n"
    "    return weights * clamp(factor, 0.0, 1.0);\n"
    "}\n"
    "vec2 CornerVertical(vec2 weights, vec4 tc, vec2 d) {\n"
    "    vec2 leftRight = step(d.xy, d.yx);\n"
    "    float sum = leftRight.x + leftRight.y;\n"
    "    vec2 rounding = vec2(0.0);\n"
    "    if (sum > 0.0) rounding = (1.0 - kCornerRounding) * leftRight / sum;\n"
    "    vec2 factor = vec2(1.0);\n"
    "    factor.x -= rounding.x * Edges(tc.xy + vec2(u_texel.x, 0.0)).y;\n"
    "    factor.x -= rounding.y * Edges(tc.zw + u_texel).y;\n"
    "    factor.y -= rounding.x * Edges(tc.xy - vec2(2.0 * u_texel.x, 0.0)).y;\n"
    "    factor.y -= rounding.y * Edges(tc.zw + vec2(-2.0 * u_texel.x, u_texel.y)).y;\n"
    "    return weights * clamp(factor, 0.0, 1.0);\n"
    "}\n"
    "void main() {\n"
    "    vec4 offset0 = vec4(v_uv.x - 0.25 * u_texel.x, v_uv.y - 0.125 * u_texel.y,\n"
    "                        v_uv.x + 1.25 * u_texel.x, v_uv.y - 0.125 * u_texel.y);\n"
    "    vec4 offset1 = vec4(v_uv.x - 0.125 * u_texel.x, v_uv.y - 0.25 * u_texel.y,\n"
    "                        v_uv.x - 0.125 * u_texel.x, v_uv.y + 1.25 * u_texel.y);\n"
    "    vec4 offset2 = vec4(offset0.x - 2.0 * kMaxSteps * u_texel.x,\n"
    "                        offset0.z + 2.0 * kMaxSteps * u_texel.x,\n"
    "                        offset1.y - 2.0 * kMaxSteps * u_texel.y,\n"
    "                        offset1.w + 2.0 * kMaxSteps * u_texel.y);\n"
    "    vec2 pixcoord = v_uv / u_texel;\n"
    "    vec4 weights = vec4(0.0);\n"
    "    vec2 e = Edges(v_uv);\n"
    "    if (e.y > 0.0) {\n"
    "        weights.xy = DiagWeights(v_uv, e);\n"
    // The diagonal pass already answered when the two weights cancel out;
    // only then is the horizontal walk worth its taps.
    "        if (weights.x == -weights.y) {\n"
    "            float left = SearchXLeft(offset0.xy, offset2.x);\n"
    "            float right = SearchXRight(offset0.zw, offset2.y);\n"
    "            float e1 = Edges(vec2(left, offset1.y)).x;\n"
    "            vec2 dist = abs(vec2(Round1(u_texel.x * left - pixcoord.x),\n"
    "                                 Round1(u_texel.x * right - pixcoord.x)));\n"
    "            float e2 = Edges(vec2(right + u_texel.x, offset1.y)).x;\n"
    "            weights.xy = Area(sqrt(dist), e1, e2, 0.0);\n"
    "            weights.xy = CornerHorizontal(weights.xy,\n"
    "                                          vec4(left, v_uv.y, right, v_uv.y), dist);\n"
    "        } else {\n"
    "            e.x = 0.0;\n"
    "        }\n"
    "    }\n"
    "    if (e.x > 0.0) {\n"
    "        float top = SearchYUp(offset1.xy, offset2.z);\n"
    "        float bottom = SearchYDown(offset1.zw, offset2.w);\n"
    "        float e1 = Edges(vec2(offset0.x, top)).y;\n"
    "        vec2 dist = abs(vec2(Round1(u_texel.y * top - pixcoord.y),\n"
    "                             Round1(u_texel.y * bottom - pixcoord.y)));\n"
    "        float e2 = Edges(vec2(offset0.x, bottom + u_texel.y)).y;\n"
    "        weights.zw = Area(sqrt(dist), e1, e2, 0.0);\n"
    "        weights.zw = CornerVertical(weights.zw,\n"
    "                                    vec4(offset0.x, top, offset0.x, bottom), dist);\n"
    "    }\n"
    "    gl_FragColor = weights;\n"
    "}\n";

const char* const kSmaaBlendSource =
    "#ifdef GL_FRAGMENT_PRECISION_HIGH\n"
    "precision highp float;\n"
    "#else\n"
    "precision mediump float;\n"
    "#endif\n"
    "varying vec2 v_uv;\n"
    "uniform sampler2D u_frame;\n"
    "uniform sampler2D u_blend;\n"
    "uniform vec2 u_texel;\n"
    "void main() {\n"
    "    vec4 a;\n"
    "    a.x = texture2D(u_blend, v_uv + vec2(u_texel.x, 0.0)).a;\n"
    "    a.y = texture2D(u_blend, v_uv + vec2(0.0, u_texel.y)).g;\n"
    "    vec2 self = texture2D(u_blend, v_uv).xz;\n"
    "    a.w = self.x;\n"
    "    a.z = self.y;\n"
    "    if (dot(a, vec4(1.0)) < 1e-5) {\n"
    "        gl_FragColor = texture2D(u_frame, v_uv);\n"
    "        return;\n"
    "    }\n"
    "    float horizontal = 0.0;\n"
    "    if (max(a.x, a.z) > max(a.y, a.w)) horizontal = 1.0;\n"
    "    vec4 blendingOffset = mix(vec4(0.0, a.y, 0.0, a.w), vec4(a.x, 0.0, a.z, 0.0),\n"
    "                              vec4(horizontal));\n"
    "    vec2 blendingWeight = mix(a.yw, a.xz, vec2(horizontal));\n"
    "    blendingWeight /= blendingWeight.x + blendingWeight.y;\n"
    "    vec4 blendingCoord = blendingOffset * vec4(u_texel.x, u_texel.y, -u_texel.x, -u_texel.y)\n"
    "                         + v_uv.xyxy;\n"
    "    vec4 color = blendingWeight.x * texture2D(u_frame, blendingCoord.xy);\n"
    "    color += blendingWeight.y * texture2D(u_frame, blendingCoord.zw);\n"
    "    color.a = 1.0;\n"
    "    gl_FragColor = color;\n"
    "}\n";

// The tables are 8-bit with an edge the mask never reaches, so a threshold of
// 0.1 is the article's HIGH preset: a difference below 10% of the luma range
// is a gradient, not an edge.
constexpr float kSmaaThreshold = 0.1f;

// The triangle covers the frame: a third vertex off each corner, so the
// interpolation across it is exact and no quad seam is visible.
constexpr float kPositions[6] = {-1.0f, -1.0f, 3.0f, -1.0f, -1.0f, 3.0f};

void* GlLibrary() {
    static void* library = [] {
        if (void* es3 = dlopen("libGLESv3.so", RTLD_NOW | RTLD_LOCAL)) {
            return es3;
        }
        return dlopen("libGLESv2.so", RTLD_NOW | RTLD_LOCAL);
    }();
    return library;
}

template <typename Function>
Function Entry(const char* name) {
    void* library = GlLibrary();
    return library != nullptr ? reinterpret_cast<Function>(dlsym(library, name)) : nullptr;
}

template <typename Function>
Function EglEntry(const char* name) {
    static void* library = dlopen("libEGL.so", RTLD_NOW | RTLD_LOCAL);
    return library != nullptr ? reinterpret_cast<Function>(dlsym(library, name)) : nullptr;
}

// The entry points this file calls. Resolved once: a dlsym per frame would cost
// more than the pass.
struct Gl {
    bool ok = false;
    void (*BindFramebuffer)(unsigned, unsigned) = nullptr;
    void (*GenFramebuffers)(int, unsigned*) = nullptr;
    unsigned char (*IsFramebuffer)(unsigned) = nullptr;
    void (*DeleteFramebuffers)(int, const unsigned*) = nullptr;
    void (*FramebufferTexture2D)(unsigned, unsigned, unsigned, unsigned, int) = nullptr;
    void (*FramebufferRenderbuffer)(unsigned, unsigned, unsigned, unsigned) = nullptr;
    unsigned (*CheckFramebufferStatus)(unsigned) = nullptr;
    void (*BindTexture)(unsigned, unsigned) = nullptr;
    void (*GenTextures)(int, unsigned*) = nullptr;
    void (*DeleteTextures)(int, const unsigned*) = nullptr;
    void (*TexImage2D)(unsigned, int, int, int, int, int, unsigned, unsigned, const void*) =
        nullptr;
    void (*TexParameteri)(unsigned, unsigned, int) = nullptr;
    void (*BindRenderbuffer)(unsigned, unsigned) = nullptr;
    void (*GenRenderbuffers)(int, unsigned*) = nullptr;
    void (*DeleteRenderbuffers)(int, const unsigned*) = nullptr;
    void (*RenderbufferStorage)(unsigned, unsigned, int, int) = nullptr;
    void (*GetIntegerv)(unsigned, int*) = nullptr;
    void (*GetVertexAttribiv)(unsigned, unsigned, int*) = nullptr;
    void (*GetVertexAttribPointerv)(unsigned, unsigned, void**) = nullptr;
    unsigned char (*IsEnabled)(unsigned) = nullptr;
    void (*Enable)(unsigned) = nullptr;
    void (*Disable)(unsigned) = nullptr;
    void (*Viewport)(int, int, int, int) = nullptr;
    void (*Scissor)(int, int, int, int) = nullptr;
    void (*ColorMask)(unsigned char, unsigned char, unsigned char, unsigned char) = nullptr;
    unsigned (*CreateShader)(unsigned) = nullptr;
    void (*ShaderSource)(unsigned, int, const char* const*, const int*) = nullptr;
    void (*CompileShader)(unsigned) = nullptr;
    void (*GetShaderiv)(unsigned, unsigned, int*) = nullptr;
    void (*GetShaderInfoLog)(unsigned, int, int*, char*) = nullptr;
    void (*DeleteShader)(unsigned) = nullptr;
    unsigned (*CreateProgram)() = nullptr;
    void (*AttachShader)(unsigned, unsigned) = nullptr;
    void (*BindAttribLocation)(unsigned, unsigned, const char*) = nullptr;
    void (*LinkProgram)(unsigned) = nullptr;
    void (*GetProgramiv)(unsigned, unsigned, int*) = nullptr;
    void (*DeleteProgram)(unsigned) = nullptr;
    void (*UseProgram)(unsigned) = nullptr;
    int (*GetUniformLocation)(unsigned, const char*) = nullptr;
    void (*Uniform1i)(int, int) = nullptr;
    void (*Uniform1f)(int, float) = nullptr;
    void (*Uniform2f)(int, float, float) = nullptr;
    void (*ActiveTexture)(unsigned) = nullptr;
    void (*BindBuffer)(unsigned, unsigned) = nullptr;
    void (*GenBuffers)(int, unsigned*) = nullptr;
    void (*BufferData)(unsigned, std::ptrdiff_t, const void*, unsigned) = nullptr;
    void (*VertexAttribPointer)(unsigned, int, unsigned, unsigned char, int, const void*) =
        nullptr;
    void (*EnableVertexAttribArray)(unsigned) = nullptr;
    void (*DisableVertexAttribArray)(unsigned) = nullptr;
    void (*DrawArrays)(unsigned, int, int) = nullptr;
    const char* (*GetString)(unsigned) = nullptr;
};

Gl LoadGl() {
    Gl gl;
    gl.BindFramebuffer = Entry<void (*)(unsigned, unsigned)>("glBindFramebuffer");
    gl.GenFramebuffers = Entry<void (*)(int, unsigned*)>("glGenFramebuffers");
    gl.IsFramebuffer = Entry<unsigned char (*)(unsigned)>("glIsFramebuffer");
    gl.DeleteFramebuffers = Entry<void (*)(int, const unsigned*)>("glDeleteFramebuffers");
    gl.FramebufferTexture2D =
        Entry<void (*)(unsigned, unsigned, unsigned, unsigned, int)>("glFramebufferTexture2D");
    gl.FramebufferRenderbuffer =
        Entry<void (*)(unsigned, unsigned, unsigned, unsigned)>("glFramebufferRenderbuffer");
    gl.CheckFramebufferStatus = Entry<unsigned (*)(unsigned)>("glCheckFramebufferStatus");
    gl.BindTexture = Entry<void (*)(unsigned, unsigned)>("glBindTexture");
    gl.GenTextures = Entry<void (*)(int, unsigned*)>("glGenTextures");
    gl.DeleteTextures = Entry<void (*)(int, const unsigned*)>("glDeleteTextures");
    gl.TexImage2D = Entry<void (*)(unsigned, int, int, int, int, int, unsigned, unsigned,
                                   const void*)>("glTexImage2D");
    gl.TexParameteri = Entry<void (*)(unsigned, unsigned, int)>("glTexParameteri");
    gl.BindRenderbuffer = Entry<void (*)(unsigned, unsigned)>("glBindRenderbuffer");
    gl.GenRenderbuffers = Entry<void (*)(int, unsigned*)>("glGenRenderbuffers");
    gl.DeleteRenderbuffers = Entry<void (*)(int, const unsigned*)>("glDeleteRenderbuffers");
    gl.RenderbufferStorage = Entry<void (*)(unsigned, unsigned, int, int)>("glRenderbufferStorage");
    gl.GetIntegerv = Entry<void (*)(unsigned, int*)>("glGetIntegerv");
    gl.GetVertexAttribiv = Entry<void (*)(unsigned, unsigned, int*)>("glGetVertexAttribiv");
    gl.GetVertexAttribPointerv =
        Entry<void (*)(unsigned, unsigned, void**)>("glGetVertexAttribPointerv");
    gl.IsEnabled = Entry<unsigned char (*)(unsigned)>("glIsEnabled");
    gl.Enable = Entry<void (*)(unsigned)>("glEnable");
    gl.Disable = Entry<void (*)(unsigned)>("glDisable");
    gl.Viewport = Entry<void (*)(int, int, int, int)>("glViewport");
    gl.Scissor = Entry<void (*)(int, int, int, int)>("glScissor");
    gl.ColorMask = Entry<void (*)(unsigned char, unsigned char, unsigned char, unsigned char)>(
        "glColorMask");
    gl.CreateShader = Entry<unsigned (*)(unsigned)>("glCreateShader");
    gl.ShaderSource = Entry<void (*)(unsigned, int, const char* const*, const int*)>(
        "glShaderSource");
    gl.CompileShader = Entry<void (*)(unsigned)>("glCompileShader");
    gl.GetShaderiv = Entry<void (*)(unsigned, unsigned, int*)>("glGetShaderiv");
    gl.GetShaderInfoLog = Entry<void (*)(unsigned, int, int*, char*)>("glGetShaderInfoLog");
    gl.DeleteShader = Entry<void (*)(unsigned)>("glDeleteShader");
    gl.CreateProgram = Entry<unsigned (*)()>("glCreateProgram");
    gl.AttachShader = Entry<void (*)(unsigned, unsigned)>("glAttachShader");
    gl.BindAttribLocation = Entry<void (*)(unsigned, unsigned, const char*)>("glBindAttribLocation");
    gl.LinkProgram = Entry<void (*)(unsigned)>("glLinkProgram");
    gl.GetProgramiv = Entry<void (*)(unsigned, unsigned, int*)>("glGetProgramiv");
    gl.DeleteProgram = Entry<void (*)(unsigned)>("glDeleteProgram");
    gl.UseProgram = Entry<void (*)(unsigned)>("glUseProgram");
    gl.GetUniformLocation = Entry<int (*)(unsigned, const char*)>("glGetUniformLocation");
    gl.Uniform1i = Entry<void (*)(int, int)>("glUniform1i");
    gl.Uniform1f = Entry<void (*)(int, float)>("glUniform1f");
    gl.Uniform2f = Entry<void (*)(int, float, float)>("glUniform2f");
    gl.ActiveTexture = Entry<void (*)(unsigned)>("glActiveTexture");
    gl.BindBuffer = Entry<void (*)(unsigned, unsigned)>("glBindBuffer");
    gl.GenBuffers = Entry<void (*)(int, unsigned*)>("glGenBuffers");
    gl.BufferData = Entry<void (*)(unsigned, std::ptrdiff_t, const void*, unsigned)>(
        "glBufferData");
    gl.VertexAttribPointer =
        Entry<void (*)(unsigned, int, unsigned, unsigned char, int, const void*)>(
            "glVertexAttribPointer");
    gl.EnableVertexAttribArray = Entry<void (*)(unsigned)>("glEnableVertexAttribArray");
    gl.DisableVertexAttribArray = Entry<void (*)(unsigned)>("glDisableVertexAttribArray");
    gl.DrawArrays = Entry<void (*)(unsigned, int, int)>("glDrawArrays");
    gl.GetString = Entry<const char* (*)(unsigned)>("glGetString");
    gl.ok = gl.BindFramebuffer != nullptr && gl.GenFramebuffers != nullptr &&
            gl.FramebufferTexture2D != nullptr && gl.FramebufferRenderbuffer != nullptr &&
            gl.CheckFramebufferStatus != nullptr && gl.BindTexture != nullptr &&
            gl.GenTextures != nullptr && gl.TexImage2D != nullptr &&
            gl.TexParameteri != nullptr && gl.BindRenderbuffer != nullptr &&
            gl.GenRenderbuffers != nullptr && gl.RenderbufferStorage != nullptr &&
            gl.GetIntegerv != nullptr && gl.GetVertexAttribiv != nullptr &&
            gl.GetVertexAttribPointerv != nullptr && gl.IsEnabled != nullptr &&
            gl.Enable != nullptr && gl.Disable != nullptr && gl.Viewport != nullptr &&
            gl.Scissor != nullptr && gl.ColorMask != nullptr && gl.CreateShader != nullptr &&
            gl.ShaderSource != nullptr && gl.CompileShader != nullptr &&
            gl.GetShaderiv != nullptr && gl.CreateProgram != nullptr &&
            gl.AttachShader != nullptr && gl.BindAttribLocation != nullptr &&
            gl.LinkProgram != nullptr && gl.GetProgramiv != nullptr &&
            gl.UseProgram != nullptr && gl.GetUniformLocation != nullptr &&
            gl.Uniform1i != nullptr && gl.Uniform1f != nullptr && gl.Uniform2f != nullptr &&
            gl.ActiveTexture != nullptr && gl.BindBuffer != nullptr &&
            gl.GenBuffers != nullptr && gl.BufferData != nullptr &&
            gl.VertexAttribPointer != nullptr && gl.EnableVertexAttribArray != nullptr &&
            gl.DisableVertexAttribArray != nullptr && gl.DrawArrays != nullptr;
    if (!gl.ok) {
        // Every entry point above is core ES 2.0, so a gap means the library
        // this process resolved against is not the driver it expects to be.
        // Saying so once is the difference between "the setting does nothing"
        // and a null call that takes the process down.
        ARMBAT_LOG_WARN("Armbat", "image: GL entry points missing, the pass stays off");
    }
    return gl;
}

Gl& Table() {
    static Gl table = LoadGl();
    return table;
}

bool HasExtension(Gl& gl, const char* name) {
    if (gl.GetString == nullptr) {
        return false;
    }
    const char* list = gl.GetString(kExtensions);
    return list != nullptr && std::strstr(list, name) != nullptr;
}

struct Egl {
    int (*QuerySurface)(void*, void*, int, int*) = nullptr;
    int (*GetConfigAttrib)(void*, void*, int, int*) = nullptr;
    void* (*GetCurrentContext)() = nullptr;
};

Egl& EglTable() {
    static Egl table = [] {
        Egl egl;
        egl.QuerySurface = EglEntry<int (*)(void*, void*, int, int*)>("eglQuerySurface");
        egl.GetConfigAttrib =
            EglEntry<int (*)(void*, void*, int, int*)>("eglGetConfigAttrib");
        egl.GetCurrentContext = EglEntry<void* (*)()>("eglGetCurrentContext");
        return egl;
    }();
    return table;
}

// The offscreen frame. The GL objects belong to the context: they survive a new
// window surface and die with the context, which is why Forget() drops them
// without a call.
struct Target {
    bool ready = false;
    bool failed = false;
    unsigned framebuffer = 0;
    unsigned color = 0;
    unsigned depth = 0;
    unsigned stencil = 0;
    int width = 0;
    int height = 0;
};

struct Program {
    bool tried = false;
    unsigned id = 0;
    int texel = -1;
    int frame = -1;
    int peak = -1;
    int threshold = -1;
    int area = -1;
    int search = -1;
    int blend = -1;
    int source = -1;
    int output = -1;
};

// The three SMAA passes and the two tables they read. The tables are uploaded
// once per context: they are 180 KiB of const data, and building them again
// for a second window would be the only visible cost of this effect.
struct Smaa {
    bool tried = false;
    unsigned area = 0;
    unsigned search = 0;
    Program edges;
    Program weights;
    Program blend;
    // The two intermediate frames: the edge mask and the blend weights. Both
    // are the size of the presented frame, and neither needs depth or stencil.
    Target mask;
    Target weights_frame;
};

// The passes, built in the context they draw in: a name from another one is
// nothing there, or an object of the guest's.
struct Effect {
    Program sharpen;
    Program xbrz;
    Program copy;
    Smaa smaa;
    // Positions live in a buffer so the pointer stays valid under a bound VAO.
    unsigned triangle = 0;
};

// The window of an application that presents from Java. There is no
// eglCreateWindowSurface on this path, so the container never learns the surface
// and cannot hand the guest an offscreen frame the way the native path does; the
// window is measured on the first presented frame and an offscreen target of the
// same size is bound from then on, so the frame is never copied at all.
struct JavaWindow {
    Target target;
    Effect effect;
};

struct State {
    Mode mode = Mode::Off;
    void* display = nullptr;
    void* surface = nullptr;
    void* current = nullptr;
    int depth_bits = 0;
    int stencil_bits = 0;
    // The thread the frame belongs to. A second context on another thread is
    // never handed the frame: the objects and the bookkeeping here are owned by
    // one thread, and a worker context drawing offscreen has nothing to present.
    std::thread::id owner{};
    Target target;
    Effect effect;
};

State g_state;
// Pending mode from the UI thread; -1 means no request. Applied on the GL thread.
std::atomic<int> g_pending{-1};
// Set by the host view layout as the actual view scale changes.
std::mutex g_scale_mutex;
std::atomic<bool> g_downscaled{false};

Mode ParseMode(int mode) {
    if (mode == static_cast<int>(Mode::Sharpen)) {
        return Mode::Sharpen;
    }
    if (mode == static_cast<int>(Mode::Smaa)) {
        return Mode::Smaa;
    }
    if (mode == static_cast<int>(Mode::Xbrz)) {
        return Mode::Xbrz;
    }
    return Mode::Off;
}

const char* ModeName(Mode mode) {
    if (mode == Mode::Smaa) {
        return "smaa";
    }
    if (mode == Mode::Sharpen) {
        return "sharpen";
    }
    if (mode == Mode::Xbrz) {
        return "xbrz";
    }
    return "off";
}

void ApplyPendingMode() {
    const int pending = g_pending.exchange(-1, std::memory_order_acq_rel);
    if (pending < 0) {
        return;
    }
    const Mode next = ParseMode(pending);
    if (next == g_state.mode) {
        return;
    }
    g_state.mode = next;
    const char* skip =
        g_downscaled.load(std::memory_order_acquire) && next != Mode::Off
            ? " (downscaled, skipped)" : "";
    ARMBAT_LOG_INFO("Armbat", "image: output %s%s", ModeName(next), skip);
}

// Client version of the context this thread made current, as the guest asked
// EGL for it. Anything below 2.0 keeps the pass away from GL entirely. It is
// per thread and not one global because a frame belongs to the thread that
// presents it: a loader that probes with a 1.x context and then draws with a
// 2.0 one would otherwise switch the pass off for the whole process, which is
// exactly what a Unity title did.
thread_local int t_version = 1;

// Set while a Java-presented frame is being sharpened. A second entry from the
// same thread would otherwise capture the state of the pass itself.
thread_local bool t_presenting = false;

// The frame of an application that presents from Java. Such an application
// builds its context and its window surface itself, so the container never sees
// either and there is nothing to redirect the way SurfaceCreated does for a
// native swap. The redirect still works, one step later: the first presented
// frame tells the pass the size of the window, and from the next
// glBindFramebuffer(0) the frame is drawn here instead. Kept by context, for the
// whole process: a GLSurfaceView that comes back from a pause has a new one, and
// a context can be released on one thread and made current on another.
std::mutex g_java_mutex;
std::unordered_map<void*, std::shared_ptr<JavaWindow>> g_java;

// Counts the changes of g_java. A thread keeps its last answer until the count
// moves, so binding a framebuffer takes no lock.
std::atomic<std::uint64_t> g_java_changes{0};

struct JavaCache {
    void* context = nullptr;
    std::uint64_t changes = 0;
    std::shared_ptr<JavaWindow> window;
};
thread_local JavaCache t_java;

// The Java window of the current context, or null. `create` adds a missing one.
JavaWindow* FindJavaWindow(bool create = false) {
    const std::uint64_t changes = g_java_changes.load(std::memory_order_acquire);
    if (changes == 0 && !create) {
        return nullptr;
    }
    void* const context = EglTable().GetCurrentContext();
    if (context == nullptr) {
        return nullptr;
    }
    if (t_java.context == context && t_java.changes == changes &&
        (t_java.window != nullptr || !create)) {
        return t_java.window.get();
    }
    const std::lock_guard<std::mutex> lock(g_java_mutex);
    std::shared_ptr<JavaWindow>& window = g_java[context];
    // An archive with a surface view of its own reports no new context, so the
    // address alone does not prove that the objects are in this one.
    const Gl& gl = Table();
    if (window != nullptr && (window->target.framebuffer == 0 || gl.IsFramebuffer == nullptr ||
                              gl.IsFramebuffer(window->target.framebuffer) == 0)) {
        window = nullptr;
        g_java_changes.fetch_add(1, std::memory_order_release);
    }
    if (window == nullptr && create) {
        window = std::make_shared<JavaWindow>();
        g_java_changes.fetch_add(1, std::memory_order_release);
    }
    t_java = {context, g_java_changes.load(std::memory_order_relaxed), window};
    if (window == nullptr) {
        g_java.erase(context);
    }
    return t_java.window.get();
}

// Forgets what was built in a context that is gone.
void DropJavaWindow(void* context) {
    const std::lock_guard<std::mutex> lock(g_java_mutex);
    if (g_java.erase(context) != 0) {
        g_java_changes.fetch_add(1, std::memory_order_release);
    }
}

// Live contexts and the version each was created with. A share group may hold
// several, and only the ones this module saw created are known; an unknown one
// is treated as 1.x, which costs sharpening and never a crash.
struct ContextEntry {
    void* context = nullptr;
    int version = 0;
};
ContextEntry g_context_versions[8];

// Contexts are created and destroyed from whichever thread the guest starts
// them on, while a lookup happens on the thread that makes one current. The
// lock is taken on those events only, never per frame.
std::mutex g_context_mutex;

// GL objects are shared between the contexts of one share group, and nothing
// here tracks the group, so the count is the only honest signal that the
// objects are gone.
int g_contexts = 0;
std::atomic<std::uint64_t> g_context_generation{0};

// Where this run writes down the GL API the guest asked EGL for, and what it
// has written so far. Every context here is owned by one thread, but the file
// is not: contexts are created from whichever thread the guest starts one on,
// so this is the one piece of state that needs a lock, and it is taken once per
// context, never per frame.
std::mutex g_probe_mutex;
std::string g_probe_path;
unsigned g_probe_mask = 0;

// Records `client_version` for the library to show after the run. The mask is
// what the file holds: an application that probes with an ES 1.x context and
// then draws with a 2.0 one is exactly the case worth reporting as both.
void NoteApi(int client_version) {
    const unsigned mask = client_version >= 2 ? 2u : 1u;
    std::lock_guard<std::mutex> lock(g_probe_mutex);
    if (g_probe_path.empty() || (g_probe_mask & mask) != 0) {
        return;
    }
    g_probe_mask |= mask;
    if (std::FILE* file = std::fopen(g_probe_path.c_str(), "wb")) {
        std::fputc('0' + static_cast<int>(g_probe_mask), file);
        std::fclose(file);
    }
}

// The guest's GL state, as far as this file touches it. Captured before the
// pass and restored after, so the guest never learns the pass ran.
struct DrawState {
    int framebuffer = 0;
    int viewport[4] = {0, 0, 0, 0};
    int scissor[4] = {0, 0, 0, 0};
    int color_mask[4] = {1, 1, 1, 1};
    int program = 0;
    int active_texture = kTexture0;
    int texture = 0;
    int texture1 = 0;
    int texture2 = 0;
    int array_buffer = 0;
    int element_array_buffer = 0;
    int renderbuffer = 0;
    int attrib_enabled = 0;
    int attrib_size = 0;
    int attrib_type = 0;
    int attrib_stride = 0;
    int attrib_normalized = 0;
    int attrib_buffer = 0;
    void* attrib_pointer = nullptr;
    int blend = 0;
    int depth = 0;
    int cull = 0;
    int stencil = 0;
    int scissor_test = 0;
};

// `units` is how many texture units the pass about to run will bind. SMAA
// reads its tables from units one and two, and a binding the guest left there
// has to come back; the sharpening pass only ever touches unit zero, and asking
// for the other two every frame would cost more than the pass it feeds.
void Capture(Gl& gl, DrawState& state, int units = 1) {
    gl.GetIntegerv(kFramebufferBinding, &state.framebuffer);
    gl.GetIntegerv(kViewport, state.viewport);
    gl.GetIntegerv(kScissorBox, state.scissor);
    gl.GetIntegerv(kColorWritemask, state.color_mask);
    gl.GetIntegerv(kCurrentProgram, &state.program);
    gl.GetIntegerv(kActiveTexture, &state.active_texture);
    gl.GetIntegerv(kArrayBufferBinding, &state.array_buffer);
    gl.GetIntegerv(kElementArrayBufferBinding, &state.element_array_buffer);
    gl.GetIntegerv(kRenderbufferBinding, &state.renderbuffer);
    gl.GetVertexAttribiv(0, kVertexAttribArrayEnabled, &state.attrib_enabled);
    gl.GetVertexAttribiv(0, kVertexAttribArraySize, &state.attrib_size);
    gl.GetVertexAttribiv(0, kVertexAttribArrayType, &state.attrib_type);
    gl.GetVertexAttribiv(0, kVertexAttribArrayStride, &state.attrib_stride);
    gl.GetVertexAttribiv(0, kVertexAttribArrayNormalized, &state.attrib_normalized);
    gl.GetVertexAttribiv(0, kVertexAttribArrayBufferBinding, &state.attrib_buffer);
    gl.GetVertexAttribPointerv(0, kVertexAttribArrayPointer, &state.attrib_pointer);
    // The texture binding is per unit, so the unit has to be the one that was
    // active when the guest set it. glActiveTexture is cheap and the guest's
    // own active unit goes back afterwards.
    gl.ActiveTexture(kTexture0);
    gl.GetIntegerv(kTextureBinding2D, &state.texture);
    if (units > 1) {
        gl.ActiveTexture(kTexture1);
        gl.GetIntegerv(kTextureBinding2D, &state.texture1);
        gl.ActiveTexture(kTexture2);
        gl.GetIntegerv(kTextureBinding2D, &state.texture2);
    }
    gl.ActiveTexture(static_cast<unsigned>(state.active_texture));
    state.blend = gl.IsEnabled(kBlend) != 0;
    state.depth = gl.IsEnabled(kDepthTest) != 0;
    state.cull = gl.IsEnabled(kCullFace) != 0;
    state.stencil = gl.IsEnabled(kStencilTest) != 0;
    state.scissor_test = gl.IsEnabled(kScissorTest) != 0;
}

void ApplyEnabled(Gl& gl, unsigned name, bool enabled) {
    if (enabled) {
        gl.Enable(name);
    } else {
        gl.Disable(name);
    }
}

void Restore(Gl& gl, const DrawState& state, int units = 1) {
    gl.BindFramebuffer(kFramebuffer, static_cast<unsigned>(state.framebuffer));
    gl.Viewport(state.viewport[0], state.viewport[1], state.viewport[2], state.viewport[3]);
    gl.Scissor(state.scissor[0], state.scissor[1], state.scissor[2], state.scissor[3]);
    gl.ColorMask(state.color_mask[0] != 0, state.color_mask[1] != 0,
                 state.color_mask[2] != 0, state.color_mask[3] != 0);
    ApplyEnabled(gl, kBlend, state.blend != 0);
    ApplyEnabled(gl, kDepthTest, state.depth != 0);
    ApplyEnabled(gl, kCullFace, state.cull != 0);
    ApplyEnabled(gl, kStencilTest, state.stencil != 0);
    ApplyEnabled(gl, kScissorTest, state.scissor_test != 0);
    gl.UseProgram(static_cast<unsigned>(state.program));
    gl.ActiveTexture(kTexture0);
    gl.BindTexture(kTexture2D, static_cast<unsigned>(state.texture));
    if (units > 1) {
        gl.ActiveTexture(kTexture1);
        gl.BindTexture(kTexture2D, static_cast<unsigned>(state.texture1));
        gl.ActiveTexture(kTexture2);
        gl.BindTexture(kTexture2D, static_cast<unsigned>(state.texture2));
    }
    gl.ActiveTexture(static_cast<unsigned>(state.active_texture));
    gl.BindRenderbuffer(kRenderbuffer, static_cast<unsigned>(state.renderbuffer));
    // The attribute's pointer belongs to its own buffer, not the global binding.
    gl.BindBuffer(kArrayBuffer, static_cast<unsigned>(state.attrib_buffer));
    gl.VertexAttribPointer(0, state.attrib_size, static_cast<unsigned>(state.attrib_type),
                           static_cast<unsigned char>(state.attrib_normalized),
                           state.attrib_stride, state.attrib_pointer);
    gl.BindBuffer(kArrayBuffer, static_cast<unsigned>(state.array_buffer));
    gl.BindBuffer(kElementArrayBuffer, static_cast<unsigned>(state.element_array_buffer));
    if (state.attrib_enabled != 0) {
        gl.EnableVertexAttribArray(0);
    } else {
        gl.DisableVertexAttribArray(0);
    }
}

// One fullscreen triangle through `program`, into the framebuffer that is
// bound right now. The caller has already snapshotted the guest's state.
void BeginPass(Gl& gl, const Program& program, int x, int y, int width, int height) {
    gl.Viewport(x, y, width, height);
    gl.Disable(kBlend);
    gl.Disable(kDepthTest);
    gl.Disable(kCullFace);
    gl.Disable(kStencilTest);
    gl.Disable(kScissorTest);
    gl.UseProgram(program.id);
}

void BindSampler(Gl& gl, int unit, int location, unsigned texture) {
    gl.ActiveTexture(kTexture0 + static_cast<unsigned>(unit));
    gl.BindTexture(kTexture2D, texture);
    gl.Uniform1i(location, unit);
}

// Non-null client pointers are invalid while a non-zero VAO is bound, so the
// pass reads its positions from a buffer instead.
void EndPass(Gl& gl, unsigned triangle) {
    gl.BindBuffer(kArrayBuffer, triangle);
    gl.EnableVertexAttribArray(0);
    gl.VertexAttribPointer(0, 2, kFloat, 0, 0, nullptr);
    gl.DrawArrays(kTriangles, 0, 3);
}

void DrawSharpened(Gl& gl, const Program& program, unsigned triangle, unsigned texture, int x,
                   int y, int width, int height) {
    BeginPass(gl, program, x, y, width, height);
    gl.Uniform2f(program.texel, 1.0f / static_cast<float>(width),
                 1.0f / static_cast<float>(height));
    gl.Uniform1f(program.peak, kPeak);
    BindSampler(gl, 0, program.frame, texture);
    EndPass(gl, triangle);
}

void DrawXbrz(Gl& gl, const Program& program, unsigned triangle, unsigned texture, int x, int y,
              int width, int height) {
    BeginPass(gl, program, x, y, width, height);
    gl.Uniform2f(program.texel, 1.0f / static_cast<float>(width),
                 1.0f / static_cast<float>(height));
    gl.Uniform2f(program.source, static_cast<float>(width), static_cast<float>(height));
    gl.Uniform2f(program.output, static_cast<float>(width), static_cast<float>(height));
    BindSampler(gl, 0, program.frame, texture);
    EndPass(gl, triangle);
}

// The edge mask. Writing zeros instead of discarding off-edge pixels is what
// keeps the frame from needing a clear, and a clear would need the clear
// colour saved and put back as well.
void DrawEdgeMask(Gl& gl, const Smaa& smaa, unsigned triangle, unsigned texture, int width,
                  int height) {
    const Program& program = smaa.edges;
    BeginPass(gl, program, 0, 0, width, height);
    gl.Uniform2f(program.texel, 1.0f / static_cast<float>(width),
                 1.0f / static_cast<float>(height));
    gl.Uniform1f(program.threshold, kSmaaThreshold);
    BindSampler(gl, 0, program.frame, texture);
    EndPass(gl, triangle);
}

void DrawWeights(Gl& gl, const Smaa& smaa, unsigned triangle, int width, int height) {
    const Program& program = smaa.weights;
    BeginPass(gl, program, 0, 0, width, height);
    gl.Uniform2f(program.texel, 1.0f / static_cast<float>(width),
                 1.0f / static_cast<float>(height));
    BindSampler(gl, 0, program.frame, smaa.mask.color);
    BindSampler(gl, 1, program.area, smaa.area);
    BindSampler(gl, 2, program.search, smaa.search);
    EndPass(gl, triangle);
}

void DrawBlend(Gl& gl, const Smaa& smaa, unsigned triangle, unsigned texture, int x, int y,
               int width, int height) {
    const Program& program = smaa.blend;
    BeginPass(gl, program, x, y, width, height);
    gl.Uniform2f(program.texel, 1.0f / static_cast<float>(width),
                 1.0f / static_cast<float>(height));
    BindSampler(gl, 0, program.frame, texture);
    BindSampler(gl, 1, program.blend, smaa.weights_frame.color);
    EndPass(gl, triangle);
}

// Draws the configured effect from `texture` into the window, which the caller
// has already bound. SMAA leaves that binding alone: it renders its two
// intermediate frames into targets of its own and ends by drawing into zero.
void DrawCopy(Gl& gl, const Program& program, unsigned triangle, unsigned texture, int x,
              int y, int width, int height) {
    BeginPass(gl, program, x, y, width, height);
    BindSampler(gl, 0, program.frame, texture);
    EndPass(gl, triangle);
}

void DrawEffect(Gl& gl, const Effect& effect, unsigned texture, int x, int y, int width,
                int height) {
    if (g_state.mode == Mode::Sharpen) {
        DrawSharpened(gl, effect.sharpen, effect.triangle, texture, x, y, width, height);
        return;
    }
    if (g_state.mode == Mode::Xbrz) {
        DrawXbrz(gl, effect.xbrz, effect.triangle, texture, x, y, width, height);
        return;
    }
    const Smaa& smaa = effect.smaa;
    gl.BindFramebuffer(kFramebuffer, smaa.mask.framebuffer);
    DrawEdgeMask(gl, smaa, effect.triangle, texture, width, height);
    gl.BindFramebuffer(kFramebuffer, smaa.weights_frame.framebuffer);
    DrawWeights(gl, smaa, effect.triangle, width, height);
    gl.BindFramebuffer(kFramebuffer, 0);
    DrawBlend(gl, smaa, effect.triangle, texture, x, y, width, height);
}

void ReleaseTarget(Gl& gl, Target& target) {
    if (target.framebuffer != 0 && gl.DeleteFramebuffers != nullptr) {
        gl.DeleteFramebuffers(1, &target.framebuffer);
    }
    if (target.color != 0 && gl.DeleteTextures != nullptr) {
        gl.DeleteTextures(1, &target.color);
    }
    if ((target.depth != 0 || target.stencil != 0) && gl.DeleteRenderbuffers != nullptr) {
        if (target.depth != 0) {
            gl.DeleteRenderbuffers(1, &target.depth);
        }
        if (target.stencil != 0) {
            gl.DeleteRenderbuffers(1, &target.stencil);
        }
    }
    target = Target{};
}

// Builds an offscreen frame at the given size. Runs inside a snapshot of the
// guest's state, because it binds a texture, a renderbuffer and the framebuffer
// itself.
bool BuildTarget(Gl& gl, Target& target, int width, int height, int depth_bits,
                 int stencil_bits) {
    target.width = width;
    target.height = height;
    gl.GenFramebuffers(1, &target.framebuffer);
    gl.GenTextures(1, &target.color);
    // The guest's active unit is not necessarily zero, and the snapshot only
    // covers unit zero's binding; the texture this pass samples is bound there.
    gl.ActiveTexture(kTexture0);
    gl.BindTexture(kTexture2D, target.color);
    gl.TexImage2D(kTexture2D, 0, static_cast<int>(kRgba), width, height, 0, kRgba,
                  kUnsignedByte, nullptr);
    gl.TexParameteri(kTexture2D, kTextureMinFilter, static_cast<int>(kLinear));
    gl.TexParameteri(kTexture2D, kTextureMagFilter, static_cast<int>(kLinear));
    gl.TexParameteri(kTexture2D, kTextureWrapS, static_cast<int>(kClampToEdge));
    gl.TexParameteri(kTexture2D, kTextureWrapT, static_cast<int>(kClampToEdge));
    gl.BindFramebuffer(kFramebuffer, target.framebuffer);
    gl.FramebufferTexture2D(kFramebuffer, kColorAttachment0, kTexture2D, target.color, 0);
    // The guest's configuration is the promise the frame is drawn under: a
    // scene without the stencil it asked for draws every shadow volume twice.
    // Depth keeps the guest's precision where the driver has it, because a
    // 16-bit buffer turns distant geometry in an old 3D game into z-fighting.
    int built_depth = 0;
    // Mali accepts depth and stencil together only in one renderbuffer.
    const bool packed = depth_bits > 0 && stencil_bits > 0 &&
        HasExtension(gl, "GL_OES_packed_depth_stencil");
    if (packed) {
        built_depth = 24;
        gl.GenRenderbuffers(1, &target.depth);
        gl.BindRenderbuffer(kRenderbuffer, target.depth);
        gl.RenderbufferStorage(kRenderbuffer, kDepth24Stencil8Oes, width, height);
        gl.FramebufferRenderbuffer(kFramebuffer, kDepthAttachment, kRenderbuffer, target.depth);
        gl.FramebufferRenderbuffer(kFramebuffer, kStencilAttachment, kRenderbuffer, target.depth);
    } else if (depth_bits > 0) {
        const bool depth24 = depth_bits > 16 && HasExtension(gl, "GL_OES_depth24");
        built_depth = depth24 ? 24 : 16;
        gl.GenRenderbuffers(1, &target.depth);
        gl.BindRenderbuffer(kRenderbuffer, target.depth);
        gl.RenderbufferStorage(kRenderbuffer,
                               depth24 ? kDepthComponent24Oes : kDepthComponent16, width,
                               height);
        gl.FramebufferRenderbuffer(kFramebuffer, kDepthAttachment, kRenderbuffer, target.depth);
    }
    if (stencil_bits > 0 && !packed) {
        gl.GenRenderbuffers(1, &target.stencil);
        gl.BindRenderbuffer(kRenderbuffer, target.stencil);
        gl.RenderbufferStorage(kRenderbuffer, kStencilIndex8, width, height);
        gl.FramebufferRenderbuffer(kFramebuffer, kStencilAttachment, kRenderbuffer,
                                   target.stencil);
    }
    const unsigned status = gl.CheckFramebufferStatus(kFramebuffer);
    target.ready = status == kFramebufferComplete;
    if (!target.ready) {
        ARMBAT_LOG_WARN("Armbat", "image: offscreen frame incomplete (0x%x), passing through",
                        status);
        ReleaseTarget(gl, target);
        return false;
    }
    ARMBAT_LOG_INFO("Armbat", "image: offscreen frame %dx%d depth=%d stencil=%d", width, height,
                    built_depth, stencil_bits > 0 ? 8 : 0);
    return true;
}

// Makes the target match the surface, if a context is current. Answers false
// when the frame cannot be taken over at all, which leaves the guest on the
// real backbuffer.
bool EnsureTarget(Gl& gl) {
    Target& target = g_state.target;
    if (!gl.ok || g_state.surface == nullptr) {
        return false;
    }
    // A frame that belongs to another thread is not this thread's to rebuild.
    if (target.ready && g_state.owner != std::this_thread::get_id()) {
        return false;
    }
    Egl& egl = EglTable();
    if (egl.QuerySurface == nullptr) {
        return false;
    }
    int width = 0;
    int height = 0;
    if (egl.QuerySurface(g_state.display, g_state.surface, kEglWidth, &width) == 0 ||
        egl.QuerySurface(g_state.display, g_state.surface, kEglHeight, &height) == 0) {
        return false;
    }
    // A surface with no size yet has nothing to redirect; the next bind or swap
    // asks again.
    if (width <= 0 || height <= 0 || target.failed) {
        return false;
    }
    if (target.ready && target.width == width && target.height == height) {
        return true;
    }
    DrawState saved;
    Capture(gl, saved);
    if (target.ready) {
        // A deleted object cannot stay bound; the caller binds the new frame
        // right after this returns.
        const unsigned old_framebuffer = target.framebuffer;
        gl.BindFramebuffer(kFramebuffer, 0);
        ReleaseTarget(gl, target);
        if (saved.framebuffer == static_cast<int>(old_framebuffer)) {
            saved.framebuffer = 0;
        }
    }
    if (!Enabled()) {
        Restore(gl, saved);
        return false;
    }
    const bool built = BuildTarget(gl, target, width, height, g_state.depth_bits,
                                   g_state.stencil_bits);
    Restore(gl, saved);
    if (!built) {
        // The driver refused the frame once and will refuse it again; retrying
        // on every bind would cost more than the pass it replaces.
        g_state.target.failed = true;
    } else {
        g_state.owner = std::this_thread::get_id();
    }
    return built;
}

// Compiles one shader. Answers zero when the driver refuses it, with the
// reason in the log: a driver that rejects a construct would otherwise leave
// the effect permanently off and silently.
unsigned CompileShader(Gl& gl, unsigned type, const char* source) {
    const unsigned shader = gl.CreateShader(type);
    gl.ShaderSource(shader, 1, &source, nullptr);
    gl.CompileShader(shader);
    int status = 0;
    gl.GetShaderiv(shader, kCompileStatus, &status);
    if (status == 0) {
        ARMBAT_LOG_WARN("Armbat", "image: %s shader was refused",
                        type == kVertexShader ? "vertex" : "fragment");
        // The driver's own words, once, at the only moment they exist. Without
        // them a refused SMAA shader is a setting that silently does nothing.
        if (gl.GetShaderInfoLog != nullptr) {
            char reason[512] = {0};
            gl.GetShaderInfoLog(shader, static_cast<int>(sizeof(reason)), nullptr, reason);
            if (reason[0] != 0) {
                ARMBAT_LOG_WARN("Armbat", "image: %s", reason);
            }
        }
        if (gl.DeleteShader != nullptr) {
            gl.DeleteShader(shader);
        }
        return 0;
    }
    return shader;
}

// Links the shared vertex shader with one fragment shader. `name` names the
// pass in the log, because a driver that refuses one link is otherwise
// indistinguishable from a setting that never reached the window.
unsigned LinkProgram(Gl& gl, const char* fragment, const char* name) {
    const unsigned vertex = CompileShader(gl, kVertexShader, kVertexSource);
    const unsigned pixel = vertex != 0 ? CompileShader(gl, kFragmentShader, fragment) : 0;
    if (pixel == 0) {
        if (vertex != 0 && gl.DeleteShader != nullptr) {
            gl.DeleteShader(vertex);
        }
        return 0;
    }
    const unsigned id = gl.CreateProgram();
    gl.AttachShader(id, vertex);
    gl.AttachShader(id, pixel);
    gl.BindAttribLocation(id, 0, "a_pos");
    gl.LinkProgram(id);
    if (gl.DeleteShader != nullptr) {
        gl.DeleteShader(vertex);
        gl.DeleteShader(pixel);
    }
    int status = 0;
    gl.GetProgramiv(id, kLinkStatus, &status);
    if (status == 0) {
        ARMBAT_LOG_WARN("Armbat", "image: %s pass was not linked, passing through", name);
        if (gl.DeleteProgram != nullptr) {
            gl.DeleteProgram(id);
        }
        return 0;
    }
    return id;
}

// Compiles the pass. Answers false when the driver refuses it, in which case
// the guest keeps the real backbuffer and the container is where it was before
// this feature existed.
bool EnsureProgram(Gl& gl, Program& program) {
    if (program.tried) {
        return program.id != 0;
    }
    program.tried = true;
    const unsigned id = LinkProgram(gl, kFragmentSource, "sharpening");
    if (id == 0) {
        return false;
    }
    program.id = id;
    program.frame = gl.GetUniformLocation(id, "u_frame");
    program.texel = gl.GetUniformLocation(id, "u_texel");
    program.peak = gl.GetUniformLocation(id, "u_peak");
    ARMBAT_LOG_INFO("Armbat", "image: sharpening pass ready");
    return true;
}

bool EnsureXbrz(Gl& gl, Program& program) {
    if (program.tried) {
        return program.id != 0;
    }
    program.tried = true;
    const unsigned id = LinkProgram(gl, kXbrzSource, "xbrz");
    if (id == 0) {
        return false;
    }
    program.id = id;
    program.frame = gl.GetUniformLocation(id, "u_frame");
    program.texel = gl.GetUniformLocation(id, "u_texel");
    program.source = gl.GetUniformLocation(id, "u_source");
    program.output = gl.GetUniformLocation(id, "u_output");
    ARMBAT_LOG_INFO("Armbat", "image: xbrz pass ready");
    return true;
}

// An intermediate frame: colour only, filtered, clamped at the edges.
bool BuildScratch(Gl& gl, Target& target, int width, int height) {
    target.width = width;
    target.height = height;
    gl.GenFramebuffers(1, &target.framebuffer);
    gl.GenTextures(1, &target.color);
    gl.ActiveTexture(kTexture0);
    gl.BindTexture(kTexture2D, target.color);
    gl.TexImage2D(kTexture2D, 0, static_cast<int>(kRgba), width, height, 0, kRgba,
                  kUnsignedByte, nullptr);
    gl.TexParameteri(kTexture2D, kTextureMinFilter, static_cast<int>(kLinear));
    gl.TexParameteri(kTexture2D, kTextureMagFilter, static_cast<int>(kLinear));
    gl.TexParameteri(kTexture2D, kTextureWrapS, static_cast<int>(kClampToEdge));
    gl.TexParameteri(kTexture2D, kTextureWrapT, static_cast<int>(kClampToEdge));
    gl.BindFramebuffer(kFramebuffer, target.framebuffer);
    gl.FramebufferTexture2D(kFramebuffer, kColorAttachment0, kTexture2D, target.color, 0);
    const unsigned status = gl.CheckFramebufferStatus(kFramebuffer);
    target.ready = status == kFramebufferComplete;
    if (!target.ready) {
        ARMBAT_LOG_WARN("Armbat", "image: smaa frame incomplete (0x%x), passing through",
                        status);
        ReleaseTarget(gl, target);
        return false;
    }
    return true;
}

// Uploads one lookup table. In ES 2.0 there is no sized internal format to ask
// for, so the table's own layout is the internal format.
unsigned MakeLookup(Gl& gl, int width, int height, unsigned format,
                    const unsigned char* data) {
    unsigned texture = 0;
    gl.GenTextures(1, &texture);
    gl.ActiveTexture(kTexture0);
    gl.BindTexture(kTexture2D, texture);
    gl.TexImage2D(kTexture2D, 0, static_cast<int>(format), width, height, 0, format,
                  kUnsignedByte, data);
    gl.TexParameteri(kTexture2D, kTextureMinFilter, static_cast<int>(kLinear));
    gl.TexParameteri(kTexture2D, kTextureMagFilter, static_cast<int>(kLinear));
    gl.TexParameteri(kTexture2D, kTextureWrapS, static_cast<int>(kClampToEdge));
    gl.TexParameteri(kTexture2D, kTextureWrapT, static_cast<int>(kClampToEdge));
    return texture;
}

// Builds the SMAA passes and the two frames they render into, once per size.
bool EnsureSmaa(Gl& gl, Smaa& smaa, int width, int height) {
    if (!smaa.tried) {
        smaa.tried = true;
        // The upload binds a texture, so it runs inside a snapshot like every
        // other call this file makes on the guest's context.
        DrawState saved;
        Capture(gl, saved);
        smaa.area = MakeLookup(gl, kSmaaAreaTexWidth, kSmaaAreaTexHeight, kLuminanceAlpha,
                               kSmaaAreaTex);
        smaa.search = MakeLookup(gl, kSmaaSearchTexWidth, kSmaaSearchTexHeight, kLuminance,
                                 kSmaaSearchTex);
        Restore(gl, saved);
        smaa.edges.id = LinkProgram(gl, kSmaaEdgesSource, "smaa edge");
        smaa.weights.id = LinkProgram(gl, kSmaaWeightsSource, "smaa weights");
        smaa.blend.id = LinkProgram(gl, kSmaaBlendSource, "smaa blend");
        if (smaa.edges.id == 0 || smaa.weights.id == 0 || smaa.blend.id == 0) {
            return false;
        }
        smaa.edges.frame = gl.GetUniformLocation(smaa.edges.id, "u_frame");
        smaa.edges.texel = gl.GetUniformLocation(smaa.edges.id, "u_texel");
        smaa.edges.threshold = gl.GetUniformLocation(smaa.edges.id, "u_threshold");
        smaa.weights.frame = gl.GetUniformLocation(smaa.weights.id, "u_edges");
        smaa.weights.texel = gl.GetUniformLocation(smaa.weights.id, "u_texel");
        smaa.weights.area = gl.GetUniformLocation(smaa.weights.id, "u_area");
        smaa.weights.search = gl.GetUniformLocation(smaa.weights.id, "u_search");
        smaa.blend.frame = gl.GetUniformLocation(smaa.blend.id, "u_frame");
        smaa.blend.texel = gl.GetUniformLocation(smaa.blend.id, "u_texel");
        smaa.blend.blend = gl.GetUniformLocation(smaa.blend.id, "u_blend");
        ARMBAT_LOG_INFO("Armbat", "image: smaa passes ready");
    }
    if (smaa.mask.failed || smaa.weights_frame.failed) {
        return false;
    }
    if (smaa.mask.ready && smaa.mask.width == width && smaa.mask.height == height &&
        smaa.weights_frame.ready) {
        return true;
    }
    DrawState saved;
    Capture(gl, saved);
    gl.BindFramebuffer(kFramebuffer, 0);
    ReleaseTarget(gl, smaa.mask);
    ReleaseTarget(gl, smaa.weights_frame);
    const bool built = BuildScratch(gl, smaa.mask, width, height) &&
                       BuildScratch(gl, smaa.weights_frame, width, height);
    Restore(gl, saved);
    if (!built) {
        // The driver refused the frame once and will refuse it again; retrying
        // every frame would cost more than the effect it replaces.
        smaa.mask.failed = true;
        return false;
    }
    return true;
}

// Uploads the fullscreen triangle once per context, touching only the buffer
// binding so the guest's attribute state is never part of this.
bool EnsureTriangle(Gl& gl, Effect& effect) {
    if (effect.triangle != 0) {
        return true;
    }
    int saved = 0;
    gl.GetIntegerv(kArrayBufferBinding, &saved);
    gl.GenBuffers(1, &effect.triangle);
    if (effect.triangle != 0) {
        gl.BindBuffer(kArrayBuffer, effect.triangle);
        gl.BufferData(kArrayBuffer, sizeof(kPositions), kPositions, kStaticDraw);
    }
    gl.BindBuffer(kArrayBuffer, static_cast<unsigned>(saved));
    return effect.triangle != 0;
}

bool EnsureCopy(Gl& gl, Effect& effect) {
    if (!EnsureTriangle(gl, effect)) {
        return false;
    }
    if (effect.copy.tried) {
        return effect.copy.id != 0;
    }
    effect.copy.tried = true;
    const unsigned id = LinkProgram(gl, kCopyFragmentSource, "copy");
    if (id == 0) {
        return false;
    }
    effect.copy.id = id;
    effect.copy.frame = gl.GetUniformLocation(id, "u_frame");
    return true;
}

// Whether the effect the user chose is ready to draw.
bool EnsureEffect(Gl& gl, Effect& effect, int width, int height) {
    if (!EnsureTriangle(gl, effect)) {
        return false;
    }
    if (g_state.mode == Mode::Sharpen) {
        return EnsureProgram(gl, effect.sharpen);
    }
    if (g_state.mode == Mode::Xbrz) {
        return EnsureXbrz(gl, effect.xbrz);
    }
    return EnsureSmaa(gl, effect.smaa, width, height);
}

// Presents the target's last frame if it was bound, then stops redirecting.
void FlushAndRelease(Gl& gl, Target& target, Effect& effect) {
    if (!target.ready) {
        return;
    }
    int bound = 0;
    gl.GetIntegerv(kFramebufferBinding, &bound);
    if (static_cast<unsigned>(bound) == target.framebuffer) {
        bool presented = false;
        if (g_state.mode != Mode::Off &&
            EnsureEffect(gl, effect, target.width, target.height)) {
            const int units = g_state.mode == Mode::Smaa ? 3 : 1;
            DrawState saved;
            Capture(gl, saved, units);
            gl.BindFramebuffer(kFramebuffer, 0);
            DrawEffect(gl, effect, target.color, 0, 0, target.width, target.height);
            saved.framebuffer = 0;
            Restore(gl, saved, units);
            presented = true;
        }
        if (!presented && EnsureCopy(gl, effect)) {
            DrawState saved;
            Capture(gl, saved);
            gl.BindFramebuffer(kFramebuffer, 0);
            DrawCopy(gl, effect.copy, effect.triangle, target.color, 0, 0, target.width,
                     target.height);
            saved.framebuffer = 0;
            Restore(gl, saved);
            presented = true;
        }
        if (!presented) {
            gl.BindFramebuffer(kFramebuffer, 0);
        }
    }
    ReleaseTarget(gl, target);
}

}  // namespace

void Configure(int mode, bool downscaled) {
    g_pending.store(-1, std::memory_order_release);
    {
        const std::lock_guard lock(g_scale_mutex);
        g_downscaled.store(downscaled, std::memory_order_release);
    }
    const Mode next = ParseMode(mode);
    if (next == g_state.mode) {
        return;
    }
    g_state.mode = next;
    // The one line that says what the run does with the frame, for the case
    // where the library and the container disagree about the setting.
    const char* skip = downscaled && next != Mode::Off ? " (downscaled, skipped)" : "";
    ARMBAT_LOG_INFO("Armbat", "image: output %s%s", ModeName(next), skip);
}

void SetDownscaled(bool downscaled) {
    bool log_skip = false;
    {
        const std::lock_guard lock(g_scale_mutex);
        const bool changed =
            g_downscaled.exchange(downscaled, std::memory_order_acq_rel) != downscaled;
        log_skip = changed && downscaled;
    }
    if (log_skip) {
        ARMBAT_LOG_INFO("Armbat", "image: output effect skipped on downscaled surface");
    }
}

void SetMode(int mode) {
    g_pending.store(mode, std::memory_order_release);
}

Mode Current() {
    return g_state.mode;
}

bool Enabled() {
    return g_state.mode != Mode::Off && !g_downscaled.load(std::memory_order_acquire);
}

namespace {

// The effect may only touch GL in a context that really offers ES 2.0.
// Enabled() stays the user's setting, because a surface is recorded before any
// context is current and that bookkeeping must not depend on the version.
bool Processable() {
    return g_state.mode != Mode::Off && t_version >= 2;
}

}  // namespace

void SurfaceCreated(void* display, void* config, void* surface) {
    if (surface == nullptr) {
        return;
    }
    g_state.display = display;
    g_state.surface = surface;
    g_state.depth_bits = 0;
    g_state.stencil_bits = 0;
    Egl& egl = EglTable();
    if (egl.GetConfigAttrib == nullptr || config == nullptr) {
        return;
    }
    int depth = 0;
    int stencil = 0;
    int samples = 0;
    egl.GetConfigAttrib(display, config, kEglDepthSize, &depth);
    egl.GetConfigAttrib(display, config, kEglStencilSize, &stencil);
    g_state.depth_bits = depth;
    g_state.stencil_bits = stencil;
    // A multisampled window cannot be reproduced by an ES 2.0 offscreen frame,
    // and the platform picks such a configuration for some surfaces. The frame
    // is redirected anyway: a slightly aliased edge is worth less than the
    // sharpening of every edge, and the setting is the user's to refuse.
    if (Enabled() && egl.GetConfigAttrib(display, config, kEglSampleBuffers, &samples) != 0 &&
        samples > 0) {
        ARMBAT_LOG_WARN("Armbat",
                        "image: window is multisampled, the pass renders it without MSAA");
    }
}

void SurfaceDestroyed(void* surface) {
    if (g_state.surface == surface) {
        g_state.surface = nullptr;
    }
    if (g_state.current == surface) {
        g_state.current = nullptr;
    }
}

void CurrentSurface(void* surface) {
    g_state.current = surface;
}

unsigned FramebufferFor(unsigned requested) {
    ApplyPendingMode();
    if (requested != 0 || !Enabled()) {
        return requested;
    }
    if (g_state.surface == nullptr) {
        // No window was ever created through the container: the application
        // presents from Java, and its frame is redirected once PresentNow() has
        // measured the window.
        const JavaWindow* const window = FindJavaWindow();
        return window != nullptr && window->target.ready ? window->target.framebuffer : requested;
    }
    if (!Processable() || g_state.current != g_state.surface) {
        return requested;
    }
    Gl& gl = Table();
    if (!gl.ok) {
        return requested;
    }
    if (!EnsureTarget(gl)) {
        return requested;
    }
    return g_state.target.ready ? g_state.target.framebuffer : requested;
}

bool IsInternalFramebuffer(unsigned id) {
    if (id == 0) {
        return false;
    }
    const JavaWindow* const window = FindJavaWindow();
    return id == g_state.target.framebuffer ||
           (window != nullptr && id == window->target.framebuffer);
}

// A swap is the one moment that proves the guest finished a frame in this
// context, so it is the honest place to say the setting does not apply here:
// an ES 1.x context is the guest's choice and the pass never touches it.
void ReportEs1() {
    static bool reported = false;
    if (reported) {
        return;
    }
    reported = true;
    ARMBAT_LOG_INFO("Armbat",
                    "image: guest context is OpenGL ES 1.x, the output effect needs 2.0 "
                    "(setting ignored)");
}

void Present(void* /*display*/, void* surface) {
    ApplyPendingMode();
    Gl& gl = Table();
    if (!gl.ok) {
        return;
    }
    if (!Enabled()) {
        if (g_state.target.ready && surface != nullptr && surface == g_state.surface &&
            g_state.owner == std::this_thread::get_id()) {
            FlushAndRelease(gl, g_state.target, g_state.effect);
        }
        return;
    }
    // The context version is judged before the surface: a guest that never made
    // an ES 2.0 context current may also present a surface this pass never
    // adopted, and "the setting does not apply here" is the more useful of the
    // two answers.
    if (!Processable()) {
        ReportEs1();
        return;
    }
    if (surface == nullptr || surface != g_state.surface) {
        return;
    }
    // The frame is built here and not at eglMakeCurrent, which is where this
    // used to happen. A driver initialises its per-context dispatch on the first
    // GL call, and a call made from inside the EGL callback that just installed
    // the context is the first one this process ever makes; on the phone this
    // feature was developed on that showed up as a jump through a null dispatch
    // entry. By the time a swap arrives the guest has already drawn a frame, so
    // the driver is warm and the call sits where every engine expects GL work.
    if (!EnsureTarget(gl) || !g_state.target.ready) {
        return;
    }
    if (g_state.owner != std::this_thread::get_id()) {
        return;
    }
    // A surface that changed size since the frame was built means the guest
    // drew somewhere this pass knows nothing about; the next bind of the window
    // rebuilds it, and this frame is left exactly as the guest presented it.
    Egl& egl = EglTable();
    int width = 0;
    int height = 0;
    if (egl.QuerySurface == nullptr ||
        egl.QuerySurface(g_state.display, surface, kEglWidth, &width) == 0 ||
        egl.QuerySurface(g_state.display, surface, kEglHeight, &height) == 0 ||
        width != g_state.target.width || height != g_state.target.height) {
        return;
    }
    // The frame is only the guest's if the window really was its draw target.
    // Zero is the platform's default and a guest may never bind it explicitly,
    // which is what the takeover below is for; a guest that wrote into one of
    // its own targets instead presents what it wrote.
    int bound = 0;
    gl.GetIntegerv(kFramebufferBinding, &bound);
    if (static_cast<unsigned>(bound) != g_state.target.framebuffer) {
        // The frame that just ended did not go into this pass's frame: it is the
        // first one of a window, or the guest draws into targets of its own.
        // Taking the window over now is what makes a guest that never binds
        // framebuffer zero work at all: the binding survives the swap, so the
        // next frame lands here and every frame after it is sharpened. The
        // frame on screen is left exactly as the guest presented it.
        if (bound == 0) {
            gl.BindFramebuffer(kFramebuffer, g_state.target.framebuffer);
        }
        return;
    }
    if (!EnsureEffect(gl, g_state.effect, g_state.target.width, g_state.target.height)) {
        return;
    }
    const Target& target = g_state.target;
    const int units = g_state.mode == Mode::Smaa ? 3 : 1;
    DrawState saved;
    Capture(gl, saved, units);
    gl.BindFramebuffer(kFramebuffer, 0);
    DrawEffect(gl, g_state.effect, target.color, 0, 0, target.width, target.height);
    Restore(gl, saved, units);
    // One line, once: without it the log cannot tell a pass that runs from a
    // setting that never reached the window.
    static bool announced = false;
    if (!announced) {
        announced = true;
        const char* verb = g_state.mode == Mode::Smaa ? "smoothing"
            : g_state.mode == Mode::Xbrz ? "xbrz blending" : "sharpening";
        ARMBAT_LOG_INFO("Armbat", "image: %s the presented frame %dx%d", verb,
                        static_cast<int>(target.width), static_cast<int>(target.height));
    }
}

namespace {

// Whether the context this thread has current is 2.0 or newer.
//
// An application that presents from Java never calls eglCreateContext through
// the container, so the version has to come from the driver. Only glGetString is
// asked, because it exists in 1.x as well: in a 1.x context every 2.0 entry
// point is an empty dispatch slot, and calling one is a jump through null rather
// than an error. Anything the string does not clearly call 2.0 or 3.x is
// treated as 1.x.
bool ContextIsModern(Gl& gl) {
    if (gl.GetString == nullptr) {
        return false;
    }
    const char* version = gl.GetString(kVersionString);
    return version != nullptr &&
        (std::strncmp(version, "OpenGL ES 2", 11) == 0 ||
         std::strncmp(version, "OpenGL ES 3", 11) == 0);
}

}  // namespace

void PresentNow() {
    perf::RecordFrame();
    ApplyPendingMode();
    // Re-entrancy is not a defensive nicety here: a nested call would capture
    // state that belongs to the pass and copy the picture it is drawing.
    if (t_presenting) {
        return;
    }
    Gl& gl = Table();
    if (!gl.ok || EglTable().GetCurrentContext == nullptr) {
        return;
    }
    if (!Enabled()) {
        JavaWindow* const window = FindJavaWindow();
        if (window != nullptr && window->target.ready) {
            FlushAndRelease(gl, window->target, window->effect);
        }
        return;
    }
    JavaWindow* const window = FindJavaWindow(true);
    if (window == nullptr) {
        return;
    }
    JavaWindow& java = *window;
    Target& target = java.target;
    if (target.failed) {
        // The driver refused the redirect once; asking again every frame would
        // cost more than the pass it replaces.
        return;
    }
    if (!ContextIsModern(gl)) {
        ReportEs1();
        return;
    }
    int viewport[4] = {0, 0, 0, 0};
    gl.GetIntegerv(kViewport, viewport);
    const int x = viewport[0];
    const int y = viewport[1];
    const int width = viewport[2];
    const int height = viewport[3];
    if (width <= 0 || height <= 0) {
        return;
    }
    int bound = 0;
    gl.GetIntegerv(kFramebufferBinding, &bound);
    if (bound != 0 && static_cast<unsigned>(bound) != target.framebuffer) {
        // Either the native path redirected the window and Present() sharpens it
        // on the swap, or the application ended its frame in a target of its
        // own. Reading the window in both cases would sharpen a picture that is
        // not the frame just drawn.
        return;
    }
    if (!EnsureEffect(gl, java.effect, width, height)) {
        return;
    }
    // Taking the window over, once and for all following frames. The binding is
    // context state and survives the swap, so the next frame the application
    // draws lands here even if it never binds a framebuffer itself; a driver
    // that refuses to copy its own window into a texture (GL_INVALID_OPERATION
    // on this phone, no multisampling involved) leaves no other way to see the
    // frame at all. Deliberately outside the state capture: this binding is
    // meant to outlive the call.
    const auto adopt = [&gl, &target]() {
        if (target.ready) {
            gl.BindFramebuffer(kFramebuffer, target.framebuffer);
        }
    };
    if (!target.ready) {
        // The window is measured here and taken over for every following frame.
        // This one is left exactly as the application presented it.
        DrawState saved;
        Capture(gl, saved);
        int depth = 0;
        int stencil = 0;
        gl.GetIntegerv(0x0d56 /* GL_DEPTH_BITS */, &depth);
        gl.GetIntegerv(0x0d57 /* GL_STENCIL_BITS */, &stencil);
        const bool built = BuildTarget(gl, target, width, height, depth, stencil);
        Restore(gl, saved);
        if (!built) {
            target.failed = true;
            return;
        }
        const char* past = g_state.mode == Mode::Smaa ? "smoothed"
            : g_state.mode == Mode::Xbrz ? "xbrz blended" : "sharpened";
        ARMBAT_LOG_INFO("Armbat", "image: java window %dx%d taken over, %s from the next frame",
                        width, height, past);
        adopt();
        return;
    }
    if (width != target.width || height != target.height) {
        // The window changed size, a rotation most likely. The target is rebuilt
        // on the next frame; this one stays the size it was drawn at.
        const unsigned old_framebuffer = target.framebuffer;
        DrawState saved;
        Capture(gl, saved);
        gl.BindFramebuffer(kFramebuffer, 0);
        ReleaseTarget(gl, target);
        if (saved.framebuffer == static_cast<int>(old_framebuffer)) {
            saved.framebuffer = 0;
        }
        Restore(gl, saved);
        return;
    }
    if (static_cast<unsigned>(bound) == target.framebuffer) {
        // The frame this call ends really is this pass's frame: draw it into
        // the window the application is about to swap.
        t_presenting = true;
        const int units = g_state.mode == Mode::Smaa ? 3 : 1;
        DrawState saved;
        Capture(gl, saved, units);
        gl.BindFramebuffer(kFramebuffer, 0);
        DrawEffect(gl, java.effect, target.color, x, y, width, height);
        Restore(gl, saved, units);
        t_presenting = false;
        static bool announced = false;
        if (!announced) {
            announced = true;
            const char* verb = g_state.mode == Mode::Smaa ? "smoothing"
                : g_state.mode == Mode::Xbrz ? "xbrz blending" : "sharpening";
            ARMBAT_LOG_INFO("Armbat", "image: %s the presented java frame %dx%d", verb, width,
                            height);
        }
        adopt();
        return;
    }
    // Bound to the window itself: either the first frame of the takeover, or an
    // application that binds framebuffer zero again each frame (that bind is
    // remapped, so a frame drawn after it arrives on the branch above). Nothing
    // to sharpen this time; the window is taken over for the next one.
    adopt();
}

void Forget() {
    g_context_generation.fetch_add(1, std::memory_order_relaxed);
    // No GL calls: the context these objects lived in is gone, and a delete
    // without a current context is undefined.
    g_state.target = Target{};
    g_state.effect = Effect{};
    g_state.surface = nullptr;
    g_state.current = nullptr;
    g_state.owner = std::thread::id{};
    t_version = 1;
}

void JavaContextCreated() {
    g_context_generation.fetch_add(1, std::memory_order_relaxed);
    if (EglTable().GetCurrentContext != nullptr) {
        DropJavaWindow(EglTable().GetCurrentContext());
    }
}

void ContextCreated(void* context, int client_version) {
    g_context_generation.fetch_add(1, std::memory_order_relaxed);
    // What the guest asked for is worth recording even when the pass is off:
    // the library shows it before the user decides whether to turn it on.
    NoteApi(client_version);
    const std::lock_guard<std::mutex> lock(g_context_mutex);
    ++g_contexts;
    for (ContextEntry& entry : g_context_versions) {
        if (entry.context == nullptr) {
            entry.context = context;
            entry.version = client_version;
            return;
        }
    }
    // More contexts alive than the table holds. Dropping the record only makes
    // the pass refuse them, which is the safe side of the trade.
}

void ContextDestroyed(void* context) {
    g_context_generation.fetch_add(1, std::memory_order_relaxed);
    DropJavaWindow(context);
    const std::lock_guard<std::mutex> lock(g_context_mutex);
    for (ContextEntry& entry : g_context_versions) {
        if (entry.context == context) {
            entry.context = nullptr;
            entry.version = 0;
            break;
        }
    }
    if (g_contexts > 0) {
        --g_contexts;
    }
    // A second context shares the objects of the first, so the frame is only
    // gone when nothing is left that could still have it bound.
    if (g_contexts == 0) {
        Forget();
    }
}

void JavaContextChanged() {
    g_context_generation.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t ContextGeneration() {
    return g_context_generation.load(std::memory_order_relaxed);
}

void CurrentContext(void* context) {
    int version = 1;
    {
        const std::lock_guard<std::mutex> lock(g_context_mutex);
        for (const ContextEntry& entry : g_context_versions) {
            if (entry.context == context) {
                version = entry.version;
                break;
            }
        }
    }
    // Per thread, so that a probe context on one thread cannot switch the pass
    // off for the context another thread is presenting from.
    t_version = version;
}

void ProbeFile(const char* path) {
    std::lock_guard<std::mutex> lock(g_probe_mutex);
    g_probe_path = path != nullptr ? path : "";
    g_probe_mask = 0;
    // The answer describes this run. A previous run's file would outlive a
    // crash before the guest's first context and claim an API nobody saw.
    if (!g_probe_path.empty()) {
        std::remove(g_probe_path.c_str());
    }
}

}  // namespace armbat::image
