#include <cstdio>
#include <cstdlib>
#include <string>

#include "armbat/guest_container.h"

// What a test answers when it passed. Not 0: a guest that ended its own process
// in the middle of a test leaves that behind.
constexpr std::uint32_t kPassed = 0x600d;

// Runs the C tests of tests/guest/ inside a container, where they reach the
// guest's own C library: every Java_test_* function of the APK's library.
int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: armbat-guest-tests <guest-tests.apk> [cache-directory]\n");
        return 2;
    }
    armbat::GuestContainer container;
    std::string error;
    if (!container.Start(&error)) {
        std::fprintf(stderr, "container: %s\n", error.c_str());
        return 2;
    }
    const std::string report =
        container.LoadApk(argv[1], argc > 2 ? argv[2] : "/data/local/tmp", 0, &error);
    if (error.empty()) {
        container.LoadArchiveLibrary("guesttest", &error);
    }
    if (!error.empty()) {
        std::fprintf(stderr, "%s%s\n", report.c_str(), error.c_str());
        return 2;
    }
    int failures = 0;
    for (const auto& test : container.BionicExports()) {
        std::uint32_t line = 0;
        std::uint32_t high = 0;
        container.RunOnGuestThread(test.address, {}, &line, &high);
        if (line == kPassed) {
            std::printf("ok   %s\n", test.symbol.c_str());
        } else {
            std::printf("FAIL %s: line %u\n", test.symbol.c_str(), line);
            ++failures;
        }
        std::fflush(stdout);
    }
    std::printf("%s (%d failure(s))\n", failures == 0 ? "PASS" : "FAIL", failures);
    std::fflush(stdout);
    // The guest's threads are still parked in the container.
    std::_Exit(failures == 0 ? 0 : 1);
}
