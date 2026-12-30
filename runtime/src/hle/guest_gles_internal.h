#pragma once

#include <cstddef>
#include <cstdint>

#include "armbat/hle.h"

namespace armbat {

using EglProc = void (*)(void);

EglProc HostEglProcAddress(const char* name);
EglProc FindEsSymbol(const char* name);
void ReportMissingSymbol(const char* name, bool es1);
EglProc GlSymbol(const char* name);
EglProc GlExtensionSymbol(const char* name);
EglProc FindEs1Symbol(const char* name);
EglProc Gl1Symbol(const char* name);
EglProc Gl1ExtensionSymbol(const char* name);

template <typename Function>
Function Gl(const char* name) {
    return reinterpret_cast<Function>(GlSymbol(name));
}

template <typename Function>
Function GlExtension(const char* name) {
    return reinterpret_cast<Function>(GlExtensionSymbol(name));
}

template <typename Function>
Function Gl1(const char* name) {
    return reinterpret_cast<Function>(Gl1Symbol(name));
}

template <typename Function>
Function Gl1Extension(const char* name) {
    return reinterpret_cast<Function>(Gl1ExtensionSymbol(name));
}

float FloatArg(HleCall& call, std::size_t index);
void RejectBuffer(const char* name, std::uint32_t address, std::size_t length);

inline constexpr std::uint64_t kGlesInvalidLength = ~std::uint64_t{0};

std::uint64_t GlesLenParam(HleCall& call, std::size_t index, bool is_signed);
[[maybe_unused]] std::uint64_t GlesLenAdd(std::uint64_t left, std::uint64_t right);
[[maybe_unused]] std::uint64_t GlesLenSub(std::uint64_t left, std::uint64_t right);
std::uint64_t GlesLenMul(std::uint64_t left, std::uint64_t right);
std::uint64_t GlesLenDiv(std::uint64_t left, std::uint64_t right);
std::uint32_t GlesFloatBits(float value);

struct GlesLeaseBuffer {
    GuestArena::ReadLease lease;
    void* data = nullptr;
    bool ok = false;
};

GlesLeaseBuffer GlesBuffer(HleCall& call, const char* name, std::uint32_t address,
                           std::uint64_t bytes, bool required);
GlesLeaseBuffer GlesString(HleCall& call, const char* name, std::uint32_t address);

}  // namespace armbat
