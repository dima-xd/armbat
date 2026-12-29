// Device microbenchmarks for the paths that sit between guest code and the
// host: JIT execution, direct and name-dispatched HLE calls, and syscalls.
// Every row prints the median ns/op over several timed samples after warmup;
// the runner takes the median across process invocations for A/B comparisons.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <string>
#include <vector>

#include "armbat/a32_machine.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_container.h"
#include "armbat/guest_kernel.h"
#include "armbat/hle.h"
#include "guest_blob.h"

namespace {

constexpr std::uint32_t kCodeAddr = 0x00001000;
constexpr std::uint32_t kCodeSize = 0x00010000;
constexpr std::uint32_t kStackAddr = 0x00100000;
constexpr std::uint32_t kStackSize = 0x00040000;
constexpr std::uint32_t kBufferA = 0x00200000;
constexpr std::uint32_t kBufferB = 0x00300000;
constexpr std::uint32_t kBufferC = 0x00400000;
constexpr std::uint32_t kBufferSize = 0x00100000;
constexpr std::uint32_t kNameAddr = 0x00500000;
constexpr std::uint32_t kTrampolineAddr = 0x00500100;
constexpr std::uint32_t kStubBase = 0x00e00000;

std::uint32_t GuestSym(std::uint32_t offset) {
    return armbat::generated::kGuestLoadAddress + offset;
}

struct Options {
    std::string only;
    std::string apk;
    std::string cache;
    std::uint32_t target_sdk = 0;
    int samples = 5;
    int warmup = 2;
    std::uint32_t hle_iterations = 200000;
    std::uint32_t syscall_iterations = 100000;
    std::uint32_t jit_iterations = 4000000;
    bool cycle_counting = true;
};

struct Sample {
    std::string name;
    std::uint32_t ops;
    std::vector<double> ns_per_op;
    std::vector<double> total_ns;
};

double Median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    const std::size_t n = values.size();
    if (n % 2 == 0) {
        return (values[n / 2 - 1] + values[n / 2]) * 0.5;
    }
    return values[n / 2];
}

void RunBench(const std::string& only, const std::string& name, std::uint32_t ops,
              int warmup, int samples, const std::function<void()>& fn) {
    if (!only.empty() && only != name) {
        return;
    }
    for (int i = 0; i < warmup; ++i) {
        fn();
    }
    Sample sample;
    sample.name = name;
    sample.ops = ops;
    for (int i = 0; i < samples; ++i) {
        const auto start = std::chrono::steady_clock::now();
        fn();
        const auto end = std::chrono::steady_clock::now();
        const double total = std::chrono::duration<double, std::nano>(end - start).count();
        sample.total_ns.push_back(total);
        sample.ns_per_op.push_back(total / static_cast<double>(ops));
    }
    const double median_ns = Median(sample.ns_per_op);
    const double median_total = Median(sample.total_ns);
    const auto [min_it, max_it] = std::minmax_element(sample.ns_per_op.begin(), sample.ns_per_op.end());
    std::printf("BENCH %s ns_per_op=%.6f total_ns=%.1f min_ns=%.6f max_ns=%.6f ops=%u samples=%d\n",
                name.c_str(), median_ns, median_total, *min_it, *max_it, ops, samples);
    std::fflush(stdout);
}

Options ParseArgs(int argc, char** argv) {
    Options options;
    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--only" && i + 1 < argc) {
            options.only = argv[++i];
        } else if (arg == "--samples" && i + 1 < argc) {
            options.samples = std::max(1, std::atoi(argv[++i]));
        } else if (arg == "--warmup" && i + 1 < argc) {
            options.warmup = std::max(0, std::atoi(argv[++i]));
        } else if (arg == "--hle-iters" && i + 1 < argc) {
            options.hle_iterations = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--syscall-iters" && i + 1 < argc) {
            options.syscall_iterations = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--jit-iters" && i + 1 < argc) {
            options.jit_iterations = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--cycles" && i + 1 < argc) {
            options.cycle_counting = std::atoi(argv[++i]) != 0;
        } else if (arg == "--apk" && i + 1 < argc) {
            options.apk = argv[++i];
        } else if (arg == "--cache" && i + 1 < argc) {
            options.cache = argv[++i];
        } else if (arg == "--sdk" && i + 1 < argc) {
            options.target_sdk = static_cast<std::uint32_t>(std::strtoul(argv[++i], nullptr, 10));
        } else if (arg == "--help" || arg == "-h") {
            std::printf(
                "usage: armbat-bench [--only NAME] [--samples N] [--warmup N]\n"
                "                    [--hle-iters N] [--syscall-iters N] [--jit-iters N]\n"
                "                    [--cycles 0|1] [--apk FILE --cache DIR --sdk N]\n");
            std::exit(0);
        } else {
            std::fprintf(stderr, "unknown argument: %s\n", arg.c_str());
            std::exit(2);
        }
    }
    return options;
}

// Real ARMv7 APK workload: boot bionic and load every native library including
// its initializers and JNI_OnLoad. This uses the same headless path as
// armbat-apk, so it measures real guest startup work without a UI.
int RunApkBench(const Options& options) {
    const std::string cache =
        options.cache.empty() ? "/data/local/tmp/armbat-realbench-cache" : options.cache;
    std::error_code mkdir_error;
    std::filesystem::create_directories(cache, mkdir_error);
    std::vector<double> boot_ns;
    std::vector<double> load_ns;
    for (int i = 0; i < options.warmup + options.samples; ++i) {
        const auto start_begin = std::chrono::steady_clock::now();
        armbat::GuestContainer container;
        armbat::SetGuestNetworkEnabled(false);
        std::string error;
        if (!container.Start(&error)) {
            std::fprintf(stderr, "container start failed: %s\n", error.c_str());
            return 1;
        }
        const auto start_end = std::chrono::steady_clock::now();
        const std::string report =
            container.LoadApk(options.apk, cache, options.target_sdk, &error);
        const auto load_end = std::chrono::steady_clock::now();
        if (!error.empty()) {
            std::fprintf(stderr, "apk load failed: %s\n", error.c_str());
            return 1;
        }
        (void)report;
        if (i >= options.warmup) {
            boot_ns.push_back(
                std::chrono::duration<double, std::nano>(start_end - start_begin).count());
            load_ns.push_back(
                std::chrono::duration<double, std::nano>(load_end - start_end).count());
        }
    }
    const auto print_row = [&](const char* name, const std::vector<double>& values) {
        const double median = Median(values);
        const auto [min_it, max_it] = std::minmax_element(values.begin(), values.end());
        std::printf("BENCH %s ns_per_op=%.1f total_ns=%.1f min_ns=%.1f max_ns=%.1f ops=1 "
                    "samples=%zu\n",
                    name, median, median, *min_it, *max_it, values.size());
        std::fflush(stdout);
    };
    print_row("real.apk_boot", boot_ns);
    print_row("real.apk_load", load_ns);
    return 0;
}

}  // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    const Options options = ParseArgs(argc, argv);
    if (!options.apk.empty()) {
        return RunApkBench(options);
    }

    armbat::GuestArena arena;
    if (!arena.Ok()) {
        std::fprintf(stderr, "arena reservation failed\n");
        return 1;
    }
    if (!arena.Map(kCodeAddr, kCodeSize) || !arena.Map(kStackAddr, kStackSize) ||
        !arena.Map(kBufferA, kBufferSize) || !arena.Map(kBufferB, kBufferSize) ||
        !arena.Map(kBufferC, kBufferSize) || !arena.Map(kNameAddr, 0x1000)) {
        std::fprintf(stderr, "arena mapping failed\n");
        return 1;
    }

    armbat::A32Machine::Config config;
    config.cycle_counting = options.cycle_counting;
    armbat::A32Machine machine(arena, config);
    machine.SetSp(kStackAddr + kStackSize - 64);
    if (!machine.LoadCode(kCodeAddr, armbat::generated::kGuestBlob, armbat::generated::kGuestBlobSize)) {
        std::fprintf(stderr, "guest blob load failed\n");
        return 1;
    }

    armbat::HleRegistry hle(machine, arena, kStubBase);
    const auto bench_handler = [](armbat::HleCall& call) { call.Return(1); };
    hle.Add("bench_hle", bench_handler);
    hle.Add("glBenchDraw", bench_handler);
    hle.Add("bench_hle_name", bench_handler);
    std::string hle_error;
    if (!hle.Prepare(&hle_error)) {
        std::fprintf(stderr, "hle prepare failed: %s\n", hle_error.c_str());
        return 1;
    }
    const std::uint32_t stub = hle.Resolve("bench_hle");
    const std::uint32_t gl_stub = hle.Resolve("glBenchDraw");
    if (stub == 0 || gl_stub == 0) {
        std::fprintf(stderr, "hle stub resolve failed\n");
        return 1;
    }

    const char* const name = "bench_hle_name";
    std::memcpy(arena.Ptr(kNameAddr), name, std::strlen(name) + 1);
    // A platform shim exports one trampoline per symbol: load the name address
    // into r12, trap by name and return. The guest calls it like any import, so
    // the row sees the same block layout as a real shim call.
    {
        const std::uint32_t word = kNameAddr;
        const std::uint32_t movw = 0xE3000000u | ((word >> 12) & 0xFu) << 16 |
                                   (12u << 12) | (word & 0xFFFu);
        const std::uint32_t movt = 0xE3400000u | ((word >> 28) & 0xFu) << 16 |
                                   (12u << 12) | ((word >> 16) & 0xFFFu);
        const std::uint32_t svc = 0xEF000000u | 0xFFFEu;
        const std::uint32_t bx_lr = 0xE12FFF1Eu;
        const std::uint32_t code[4] = {movw, movt, svc, bx_lr};
        std::memcpy(arena.Ptr(kTrampolineAddr), code, sizeof(code));
    }

    armbat::GuestKernel kernel(machine, arena,
                               armbat::KernelConfig{0x07000000, 0x07800000, 0x07800000, 0x08000000});
    std::string kernel_error;
    if (!kernel.Prepare(&kernel_error)) {
        std::fprintf(stderr, "kernel prepare failed: %s\n", kernel_error.c_str());
        return 1;
    }

    const auto check = [&](const char* what, bool ok, std::uint32_t value) {
        if (!ok) {
            std::fprintf(stderr, "validation failed: %s (value=%u)\n", what, value);
            std::exit(1);
        }
    };

    const std::uint32_t hle_check =
        machine.Call(GuestSym(armbat::generated::sym::bench_hle), {stub, 1000});
    check("bench_hle", hle_check == 0, hle_check);
    const std::uint32_t gl_check =
        machine.Call(GuestSym(armbat::generated::sym::bench_hle), {gl_stub, 1000});
    check("bench_gl", gl_check == 0, gl_check);
    const std::uint32_t name_check =
        machine.Call(GuestSym(armbat::generated::sym::bench_hle_name), {kNameAddr, 1000});
    check("bench_hle_name", name_check == 0, name_check);
    const std::uint32_t shim_check =
        machine.Call(GuestSym(armbat::generated::sym::bench_hle), {kTrampolineAddr, 1000});
    check("bench_hle_shim", shim_check == 0, shim_check);
    const std::uint32_t syscall_check =
        machine.Call(GuestSym(armbat::generated::sym::bench_syscall), {1000});
    check("bench_syscall", syscall_check != 0, syscall_check);
    const std::uint32_t clock_check =
        machine.Call(GuestSym(armbat::generated::sym::bench_syscall_clock_gettime),
                     {kBufferA, 1000});
    check("bench_clock_gettime", clock_check == 0, clock_check);

    // Discard the first guest run so translation of the benchmark loops is not
    // charged to a timed sample.
    machine.Call(GuestSym(armbat::generated::sym::bench_int), {1000});

    RunBench(options.only, "jit.int", options.jit_iterations, options.warmup, options.samples, [&] {
        machine.Call(GuestSym(armbat::generated::sym::bench_int), {options.jit_iterations});
    });
    RunBench(options.only, "jit.neon_reg", 250000, options.warmup, options.samples, [&] {
        machine.Call(GuestSym(armbat::generated::sym::bench_neon_reg), {250000});
    });
    RunBench(options.only, "hle.stub", options.hle_iterations, options.warmup, options.samples, [&] {
        machine.Call(GuestSym(armbat::generated::sym::bench_hle), {stub, options.hle_iterations});
    });
    RunBench(options.only, "hle.gl", options.hle_iterations, options.warmup, options.samples, [&] {
        machine.Call(GuestSym(armbat::generated::sym::bench_hle), {gl_stub, options.hle_iterations});
    });
    RunBench(options.only, "hle.name", options.hle_iterations, options.warmup, options.samples, [&] {
        machine.Call(GuestSym(armbat::generated::sym::bench_hle_name), {kNameAddr, options.hle_iterations});
    });
    RunBench(options.only, "hle.shim", options.hle_iterations, options.warmup, options.samples, [&] {
        machine.Call(GuestSym(armbat::generated::sym::bench_hle),
                     {kTrampolineAddr, options.hle_iterations});
    });
    RunBench(options.only, "arena.lock", options.hle_iterations, options.warmup,
             options.samples, [&] {
        for (std::uint32_t i = 0; i < options.hle_iterations; ++i) {
            const auto lease = arena.LockForRead();
            (void)lease;
        }
    });
    RunBench(options.only, "arena.lease", options.hle_iterations, options.warmup,
             options.samples, [&] {
        for (std::uint32_t i = 0; i < options.hle_iterations; ++i) {
            const auto lease = arena.Lease(kBufferA, 64);
            (void)lease;
        }
    });
    RunBench(options.only, "arena.nested", options.hle_iterations, options.warmup,
             options.samples, [&] {
        for (std::uint32_t i = 0; i < options.hle_iterations; ++i) {
            const auto outer = arena.LockForRead();
            const auto inner = arena.Lease(kBufferA, 64);
            (void)outer;
            (void)inner;
        }
    });
    RunBench(options.only, "jit.vfp", 250000, options.warmup, options.samples, [&] {
        machine.Call(GuestSym(armbat::generated::sym::bench_vfp_reg), {250000});
    });
    RunBench(options.only, "jit.neon_heavy", 250000, options.warmup, options.samples, [&] {
        machine.Call(GuestSym(armbat::generated::sym::bench_neon_heavy), {250000});
    });
    RunBench(options.only, "jit.mem", 2000000, options.warmup, options.samples, [&] {
        machine.Call(GuestSym(armbat::generated::sym::bench_mem),
                     {kBufferA, kBufferB, 1024, 1954});
    });
    RunBench(options.only, "jit.neon_mem", 204800, options.warmup, options.samples, [&] {
        machine.Call(GuestSym(armbat::generated::sym::bench_neon),
                     {kBufferA, kBufferB, kBufferC, 1024, 200});
    });
    RunBench(options.only, "syscall.gettid", options.syscall_iterations, options.warmup,
             options.samples, [&] {
                 machine.Call(GuestSym(armbat::generated::sym::bench_syscall), {options.syscall_iterations});
             });
    RunBench(options.only, "syscall.clock_gettime", options.syscall_iterations, options.warmup,
             options.samples, [&] {
                 machine.Call(GuestSym(armbat::generated::sym::bench_syscall_clock_gettime),
                              {kBufferA, options.syscall_iterations});
             });
    return 0;
}
