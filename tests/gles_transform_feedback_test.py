#!/usr/bin/env python3
"""Compile the production transform-feedback handler with a fake guest and driver.

Runs on a 64-bit host without Android, a GPU context or proprietary game data.
This checks marshalling, not the real HleCall memory implementation or driver.
Usage: python3 tests/gles_transform_feedback_test.py [--compiler clang++]
       python tests/gles_transform_feedback_test.py --compiler zig.exe c++
"""
import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile


PREFIX = r'''
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <vector>

static_assert(sizeof(void*) == 8, "exercise the ARM32-to-64-bit pointer boundary");
struct HleCall {
    static constexpr std::uint32_t base = 0xffffc000u;
    std::array<std::uint32_t, 4> args{17, 3, base + 0x100, 0x8c8c};
    std::array<unsigned char, 0x4000> memory{};
    std::array<bool, 4> mapped{true, true, false, true};
    unsigned reads = 0;
    std::uint32_t Arg(std::size_t index) const { return args.at(index); }
    bool CopyIn(std::uint32_t address, void* destination, std::size_t size) {
        ++reads;
        if (address < base || size > memory.size() - (address - base)) return false;
        const std::size_t offset = address - base;
        for (std::size_t i = 0; i < size; ++i) {
            if (!mapped[(offset + i) / 0x1000]) return false;
        }
        std::memcpy(destination, memory.data() + offset, size);
        return true;
    }
    bool ReadCString(std::uint32_t address, std::string& out, std::size_t limit) {
        out.clear();
        for (std::size_t i = 0; i < limit; ++i) {
            const std::uint64_t cursor = static_cast<std::uint64_t>(address) + i;
            if (cursor > std::numeric_limits<std::uint32_t>::max()) return false;
            char ch = 0;
            if (!CopyIn(static_cast<std::uint32_t>(cursor), &ch, 1)) return false;
            if (ch == '\0') return true;
            out += ch;
        }
        return false;
    }
    void Pointer(unsigned index, std::uint32_t address) {
        std::memcpy(memory.data() + 0x100 + index * sizeof(address), &address, sizeof(address));
    }
    void Name(unsigned index, const std::string& name, std::size_t offset) {
        std::memcpy(memory.data() + offset, name.c_str(), name.size() + 1);
        Pointer(index, base + static_cast<std::uint32_t>(offset));
    }
};
struct HleRegistry {
    std::function<void(HleCall&)> handler;
    void Add(const char* name, std::function<void(HleCall&)> fn) {
        if (std::strcmp(name, "glTransformFeedbackVaryings") == 0) handler = std::move(fn);
    }
};
bool available = true;
unsigned calls = 0, rejects = 0, program = 0, mode = 0;
int count = 0;
bool null_names = false;
std::vector<std::string> names;
void Driver(unsigned p, int n, const char* const* strings, unsigned m) {
    ++calls;
    program = p; count = n; mode = m; null_names = strings == nullptr;
    names.clear();
    for (int i = 0; i < n; ++i) names.emplace_back(strings[i]);
}
template <typename Function> Function Gl(const char*) {
    return available ? reinterpret_cast<Function>(&Driver) : nullptr;
}
void RejectBuffer(const char*, std::uint32_t, std::size_t) { ++rejects; }
void Register(HleRegistry& registry) {
'''

SUFFIX = r'''
}
int failures = 0, checks = 0;
void Check(bool condition, const char* name) {
    ++checks;
    std::printf("%s %s\n", condition ? "PASS" : "FAIL", name);
    if (!condition) ++failures;
}
HleCall Valid() {
    HleCall call;
    call.Name(0, "out_pos", 0x500);
    call.Name(1, "out_normal", 0x540);
    call.Name(2, "out_tangent", 0x580);
    return call;
}
int main(int argc, char**) {
    available = argc == 1; // Separate process: the production resolver is cached.
    HleRegistry registry;
    Register(registry);
    Check(static_cast<bool>(registry.handler), "entry point is registered");
    if (!registry.handler) return 1;
    if (!available) {
        auto call = Valid();
        registry.handler(call);
        Check(calls == 0 && call.reads == 0, "missing host driver does not read guest memory");
        return failures ? 1 : 0;
    }
    auto invoke = [&](HleCall& call) { calls = rejects = 0; registry.handler(call); };
    auto call = Valid();
    invoke(call);
    Check(calls == 1 && rejects == 0 && program == 17 && count == 3 && mode == 0x8c8c &&
          names == std::vector<std::string>{"out_pos", "out_normal", "out_tangent"},
          "32-bit guest pointer array becomes real host strings");
    invoke(call);
    Check(calls == 1 && names.size() == 3, "repeated calls are forwarded");
    call.args[1] = 0; call.args[2] = 0xffffffffu; call.reads = 0;
    invoke(call);
    Check(calls == 1 && count == 0 && null_names && call.reads == 0,
          "zero count forwards without dereferencing ignored pointers");
    call.args[1] = 0xffffffffu;
    invoke(call);
    Check(calls == 1 && count == -1 && null_names && call.reads == 0,
          "negative count reaches driver validation without allocation");
    call = Valid(); call.args[1] = 64;
    for (unsigned i = 0; i < 64; ++i) call.Pointer(i, HleCall::base + 0x500);
    invoke(call);
    Check(calls == 1 && count == 64 && names.size() == 64 && names.back() == "out_pos",
          "64 varying names are supported");
    call.args[1] = 65; call.reads = 0;
    invoke(call);
    Check(calls == 0 && rejects == 1 && call.reads == 0, "oversized count rejected before reading");
    call = Valid(); call.args[2] = 0;
    invoke(call);
    Check(calls == 0 && rejects == 1, "null pointer array rejected");
    call = Valid(); call.args[2] = HleCall::base + 0x2000;
    invoke(call);
    Check(calls == 0 && rejects == 1, "unmapped pointer array rejected");
    call = Valid(); call.args[1] = 1; call.args[2] = HleCall::base + 0x1ffe;
    invoke(call);
    Check(calls == 0 && rejects == 1, "pointer array crossing into unmapped page rejected");
    call = Valid(); call.Pointer(1, 0);
    invoke(call);
    Check(calls == 0 && rejects == 1, "null varying rejected without partial driver call");
    call = Valid(); call.Pointer(1, HleCall::base + 0x2000);
    invoke(call);
    Check(calls == 0 && rejects == 1, "unmapped varying rejected");
    call = Valid(); call.args[1] = 1;
    call.Name(0, std::string(1023, 'a'), 0x800);
    invoke(call);
    Check(calls == 1 && names[0].size() == 1023, "terminator in final allowed byte accepted");
    call.Name(0, std::string(1024, 'a'), 0x800);
    invoke(call);
    Check(calls == 0 && rejects == 1, "missing terminator inside bound rejected");
    call = Valid(); call.args[1] = 1; call.Name(0, "cross_page", 0xffc);
    invoke(call);
    Check(calls == 1 && names[0] == "cross_page", "name crossing mapped pages accepted");
    call = Valid(); call.args[1] = 1; call.Name(0, "cross_page", 0x1ffc);
    invoke(call);
    Check(calls == 0 && rejects == 1, "name crossing unmapped page rejected");
    call = Valid(); call.args[1] = 1; call.Pointer(0, 0xffffffffu); call.memory.back() = 'a';
    invoke(call);
    Check(calls == 0 && rejects == 1, "name cannot wrap around 4 GiB guest address space");
    std::printf("%d checks, %d failures (fake guest and driver)\n", checks, failures);
    return failures ? 1 : 0;
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', nargs='+', help='C++ compiler command; defaults to CXX or c++')
    args = parser.parse_args()
    compiler = args.compiler or [os.environ.get('CXX', 'c++')]
    if not shutil.which(compiler[0]):
        parser.error('C++ compiler not found: ' + compiler[0])
    root = Path(__file__).resolve().parents[1]
    source = (root / 'runtime/src/hle/guest_gles.cpp').read_text(encoding='utf-8')
    match = re.search(r'    registry\.Add\("glTransformFeedbackVaryings",.*?\n    \}\);', source, re.S)
    if not match:
        raise SystemExit('FAIL: production glTransformFeedbackVaryings handler is missing')
    # Compile the handler itself; do not maintain a second copy of its logic.
    with tempfile.TemporaryDirectory(prefix='armbat-gles-test-') as temporary:
        directory = Path(temporary)
        fixture = directory / 'transform_feedback.cpp'
        executable = directory / ('transform_feedback.exe' if os.name == 'nt' else 'transform_feedback')
        fixture.write_text(PREFIX + match[0] + SUFFIX, encoding='utf-8')
        subprocess.run([*compiler, '-std=c++20', '-Wall', '-Wextra', '-Werror', str(fixture),
                        '-o', str(executable)], check=True)
        subprocess.run([str(executable)], check=True)
        subprocess.run([str(executable), 'missing-driver'], check=True)


if __name__ == '__main__':
    main()
