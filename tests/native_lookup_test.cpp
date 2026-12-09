// Checks armbat::ResolveLoadedNative against ART's lookup: of the libraries the
// Java side loaded, the first in path order whose dlsym finds a name binds it,
// whatever order they were loaded in. dlsym is a stand-in here; on the device
// it is the guest linker's, which also searches a library's dependencies.
#include <stdio.h>

#include <cstdint>
#include <initializer_list>
#include <map>
#include <string>
#include <utility>

#include "armbat/native_lookup.h"

namespace {

int failures = 0;

void Check(bool condition, const char* what, std::uint32_t got, std::uint32_t expected) {
    if (condition) {
        printf("  ok   %s\n", what);
        return;
    }
    printf("  FAIL %s: got 0x%x, expected 0x%x\n", what, got, expected);
    ++failures;
}

constexpr std::uint32_t kA = 1;       // libdupa.so, exports the name
constexpr std::uint32_t kB = 2;       // libdupb.so, exports the name
constexpr std::uint32_t kParent = 3;  // libParent.so, exports nothing, needs libdupb.so
constexpr std::uint32_t kOther = 4;   // libother.so, unrelated

constexpr std::uint32_t kInA = 0x1000;
constexpr std::uint32_t kInB = 0x2000;

const std::string kName = "Java_com_example_Probe_which";

std::uint32_t Dlsym(std::uint32_t handle, const std::string& name) {
    if (name != kName) {
        return 0;
    }
    switch (handle) {
        case kA:
            return kInA;
        case kB:
        case kParent:  // found in its dependency
            return kInB;
        default:
            return 0;
    }
}

// The libraries as the Java side loaded them, one at a time, in `order`.
std::map<std::string, std::uint32_t> Loaded(std::initializer_list<std::pair<const char*, std::uint32_t>> order) {
    std::map<std::string, std::uint32_t> loaded;
    for (const auto& [path, handle] : order) {
        loaded.emplace(path, handle);
    }
    return loaded;
}

std::uint32_t Resolve(const std::map<std::string, std::uint32_t>& loaded) {
    return armbat::ResolveLoadedNative(loaded, kName, Dlsym);
}

}  // namespace

int main() {
    printf("two libraries export the name\n");
    {
        const std::uint32_t ab = Resolve(Loaded({{"/lib/libdupa.so", kA}, {"/lib/libdupb.so", kB}}));
        const std::uint32_t ba = Resolve(Loaded({{"/lib/libdupb.so", kB}, {"/lib/libdupa.so", kA}}));
        Check(ab == kInA, "loaded a then b: the first path binds it", ab, kInA);
        Check(ba == kInA, "loaded b then a: still the first path", ba, kInA);
    }

    printf("only one of them is loaded\n");
    {
        const std::uint32_t b = Resolve(Loaded({{"/lib/libdupb.so", kB}}));
        Check(b == kInB, "the loaded one binds it", b, kInB);
    }

    printf("a loaded library finds the name in its dependency\n");
    {
        // "libP" sorts before "libd": paths compare byte by byte.
        const std::uint32_t found =
            Resolve(Loaded({{"/lib/libdupa.so", kA}, {"/lib/libParent.so", kParent}}));
        Check(found == kInB, "the dependency of the first path binds it", found, kInB);
    }

    printf("no loaded library has the name\n");
    {
        const std::uint32_t none = Resolve(Loaded({{"/lib/libother.so", kOther}}));
        Check(none == 0, "nothing binds it", none, 0);
        const std::uint32_t empty = Resolve(Loaded({}));
        Check(empty == 0, "nothing loaded", empty, 0);
    }

    printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
