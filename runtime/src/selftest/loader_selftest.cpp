#include "armbat/selftest.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <iterator>

#include <unistd.h>

#include "armbat/a32_machine.h"
#include "armbat/detail/report.h"
#include "armbat/guest_apk.h"
#include "armbat/dynamic_loader.h"
#include "armbat/elf32_loader.h"
#include "armbat/guest_arena.h"
#include "armbat/guest_heap.h"
#include "armbat/guest_kernel.h"
#include "armbat/hle.h"
#include "armbat/guest_pthread.h"
#include "armbat/kernel_helpers.h"
#include "guest_lib.h"
#include "guest_lib_missing.h"
#include "guest_apk.h"
#include "guest_apk_armeabi.h"

namespace armbat {
namespace {

// Clear of the HLE data area the registry below carves out of
// 0x01000000-0x02000000: the images this test loads must not land in it.
constexpr std::uint32_t kLibBase = 0x05000000;
constexpr std::uint32_t kTrapAddr = 0x00F00000;
constexpr std::uint32_t kStubAddr = 0x00E00000;
constexpr std::uint32_t kDataAddr = 0x00500000;
constexpr std::uint32_t kHeapBase = 0x02000000;
constexpr std::uint32_t kHeapSize = 0x02000000;
constexpr std::uint32_t kDlopenBase = 0x04000000;
// The whole 32-bit space, like the container: the kernel helper page lives at
// 0xffff0000 and an arena smaller than the address space cannot map it, which
// would leave the atomics suite calling into nothing.
constexpr std::uint64_t kArenaSize = 0x1'0000'0000ull;
constexpr std::uint32_t kStackAddr = 0x00800000;
constexpr std::uint32_t kStackSize = 0x00040000;

// SVC #0xFFFFFF: returning guest code lands here and halts the JIT. SVC #0 is
// the Linux syscall trap and must stay free for guest libc.
constexpr std::uint32_t kHaltInstruction = 0xEFFFFFFFu;

}  // namespace

SuiteReport RunLoaderSelftest() {
    detail::Reporter report;
    const std::string header = "armbat ELF32 loader\n";

    auto finish = [&]() {
        SuiteReport result;
        result.text = report.Text(header);
        result.failures = report.Failures();
        return result;
    };

    GuestArena arena(kArenaSize);
    if (!arena.Ok()) {
        report.Fail("arena.reserve", arena.Error() ? arena.Error() : "unknown");
        return finish();
    }

    if (!arena.Map(kTrapAddr, 0x1000) || !arena.Map(kStackAddr, kStackSize) ||
        !arena.Map(kDataAddr, 0x1000)) {
        report.Fail("arena.map", "cannot map trap page, stack or data page");
        return finish();
    }
    std::memcpy(arena.Ptr(kTrapAddr), &kHaltInstruction, sizeof(kHaltInstruction));
    if (!InstallKernelHelpers(arena)) {
        report.Fail("arena.kernel_helpers", "cannot map the vector page at 0xffff0000");
        return finish();
    }

    A32Machine machine(arena);
    machine.SetSp(kStackAddr + kStackSize - 64);
    machine.SetReturnTrap(kTrapAddr);

    GuestHeap heap(arena, kHeapBase, kHeapSize);
    std::string heap_error;
    if (!heap.Init(&heap_error)) {
        report.Fail("heap.init", heap_error);
        return finish();
    }

    HleRegistry hle(machine, arena, kStubAddr);
    RegisterExtraFunctions(hle);
    RegisterGlesFunctions(hle);

    // The OES framebuffer object and blend names are resolved by the GLES 1.x
    // dispatch path. Check that both statically imported symbols and eglGetProcAddress-
    // style lookups can resolve the complete OES surface.
    static constexpr const char* kFramebufferOesFunctions[] = {
        "glIsRenderbufferOES",
        "glBindRenderbufferOES",
        "glDeleteRenderbuffersOES",
        "glGenRenderbuffersOES",
        "glRenderbufferStorageOES",
        "glGetRenderbufferParameterivOES",
        "glIsFramebufferOES",
        "glBindFramebufferOES",
        "glDeleteFramebuffersOES",
        "glGenFramebuffersOES",
        "glCheckFramebufferStatusOES",
        "glFramebufferTexture2DOES",
        "glFramebufferRenderbufferOES",
        "glGetFramebufferAttachmentParameterivOES",
        "glGenerateMipmapOES",
    };
    static constexpr const char* kBlendOesFunctions[] = {
        "glBlendFuncSeparateOES",
        "glBlendEquationOES",
        "glBlendEquationSeparateOES",
    };
    bool framebuffer_oes_resolves = true;
    std::string missing_framebuffer_oes;
    for (const char* name : kFramebufferOesFunctions) {
        if (hle.Resolve(name) == 0) {
            framebuffer_oes_resolves = false;
            if (!missing_framebuffer_oes.empty()) {
                missing_framebuffer_oes += ", ";
            }
            missing_framebuffer_oes += name;
        }
    }
    const std::string framebuffer_oes_detail =
        framebuffer_oes_resolves
            ? "all 15 GL_OES_framebuffer_object entry points resolve"
            : "missing: " + missing_framebuffer_oes;
    report.Check("gles.framebuffer_oes_exports", framebuffer_oes_resolves,
                 framebuffer_oes_detail);
    std::string missing_blend_oes;
    for (const char* name : kBlendOesFunctions) {
        if (hle.Resolve(name) == 0) {
            missing_blend_oes += missing_blend_oes.empty() ? name : std::string(", ") + name;
        }
    }
    report.Check("gles.blend_oes_exports", missing_blend_oes.empty(),
                 missing_blend_oes.empty() ? "all GLES 1.x blend extension entry points resolve"
                                           : "missing: " + missing_blend_oes);
    const std::string missing_host = MissingHostExtensionCalls();
    report.Check("gles.extension_host_calls", missing_host.empty(),
                 missing_host.empty() ? "the host has the blend and mipmap functions of both contexts"
                                      : "missing on the host: " + missing_host);

    hle.Add("__armbat_probe_missing", [](HleCall& call) { call.Return(0); });

    Elf32Loader loader(arena);
    AddSystemLibraries(loader);
    DynamicLoader dynamic(machine, arena, loader, kDlopenBase);
    dynamic.RegisterFunctions(hle);
    loader.SetImportResolver([&hle, &dynamic](std::string_view name) {
        if (const std::uint32_t address = dynamic.Resolve(name); address != 0) {
            return address;
        }
        return hle.Resolve(name);
    });

    std::string hle_error;
    if (!hle.Prepare(&hle_error)) {
        report.Fail("hle.prepare", hle_error);
        return finish();
    }
    report.Pass("hle.prepare", detail::Format("%zu host functions, %u MiB guest heap",
                                              hle.Count(), kHeapSize >> 20));

    // The mmap window cannot be anywhere below 0x02000000 (HLE data), inside the
    // heap (0x02000000-0x04000000), the images (from kLibBase up) or 0x01000000-
    // 0x02000000, which the HLE hands out to the guest as strings and asset
    // buffers: GuestMemory refuses a range someone else has mapped, so a window
    // over any of them turns every mmap into ENOMEM. The top of the arena is the
    // only free part, and it is split with brk.
    GuestKernel kernel(machine, arena,
                       KernelConfig{0x07000000, 0x07800000, 0x07800000, 0x08000000});
    std::string kernel_error;
    if (!kernel.Prepare(&kernel_error)) {
        report.Fail("kernel.prepare", kernel_error);
        return finish();
    }

    {
        const std::uint32_t first = heap.Allocate(100);
        const std::uint32_t second = heap.Allocate(200);
        report.Check("heap.alloc",
                     first != 0 && second != 0 && first % 8 == 0 && second % 8 == 0 &&
                         first != second,
                     detail::Format("0x%08x and 0x%08x, 8-byte aligned", first, second));

        heap.Release(first);
        const std::uint32_t reused = heap.Allocate(90);
        report.Check("heap.reuse", reused == first,
                     detail::Format("90 bytes reused the 100-byte hole at 0x%08x", reused));
        heap.Release(reused);
        heap.Release(second);
        report.Check("heap.release", heap.InUse() == 0,
                     detail::Format("in use after release: %u bytes", heap.InUse()));
    }
    {
        const std::uint32_t low = heap.Allocate(1000);
        const std::uint32_t middle = heap.Allocate(1000);
        const std::uint32_t high = heap.Allocate(1000);
        heap.Release(middle);
        heap.Release(high);
        const std::uint32_t merged = heap.Allocate(1900);
        report.Check("heap.coalesce", merged == middle,
                     detail::Format("1900 bytes fit the merged 2000-byte hole at 0x%08x "
                                    "(middle 0x%08x)",
                                    merged, middle));
        heap.Release(low);
        heap.Release(merged);
        report.Check("heap.coalesce_empty", heap.InUse() == 0,
                     detail::Format("in use after release: %u bytes", heap.InUse()));
    }
    {
        // Random allocate/free with content verification: catches broken
        // boundary tags, double reuse of a block, and missed coalescing.
        struct Slot {
            std::uint32_t address = 0;
            std::uint32_t size = 0;
            std::uint32_t seed = 0;
        };
        std::vector<Slot> slots(96);
        std::uint32_t random = 0x12345678u;
        const auto next = [&random]() {
            random = random * 1664525u + 1013904223u;
            return random;
        };

        bool ok = true;
        std::string detail = "4000 operations";
        for (int step = 0; step < 4000 && ok; ++step) {
            Slot& slot = slots[next() % slots.size()];
            if (slot.address != 0) {
                for (std::uint32_t offset = 0; offset + 4 <= slot.size; offset += 4) {
                    std::uint32_t value = 0;
                    std::memcpy(&value, arena.Ptr(slot.address + offset), sizeof(value));
                    if (value != slot.seed + offset) {
                        ok = false;
                        detail = detail::Format("slot corrupted at step %d, offset %u", step,
                                                offset);
                        break;
                    }
                }
                heap.Release(slot.address);
                slot = Slot{};
            } else {
                const std::uint32_t size = 8 + next() % 300;
                const std::uint32_t address = heap.Allocate(size);
                if (address == 0) {
                    continue;
                }
                if (address % 8 != 0) {
                    ok = false;
                    detail = detail::Format("unaligned allocation 0x%08x at step %d", address,
                                            step);
                    break;
                }
                for (const Slot& other : slots) {
                    if (other.address == 0) {
                        continue;
                    }
                    const bool overlaps = address < other.address + other.size &&
                                          other.address < address + size;
                    if (overlaps) {
                        ok = false;
                        detail = detail::Format("0x%08x overlaps 0x%08x at step %d", address,
                                                other.address, step);
                        break;
                    }
                }
                if (!ok) {
                    break;
                }
                slot = Slot{address, size, next()};
                for (std::uint32_t offset = 0; offset + 4 <= size; offset += 4) {
                    const std::uint32_t value = slot.seed + offset;
                    std::memcpy(arena.Ptr(address + offset), &value, sizeof(value));
                }
            }
        }
        for (const Slot& slot : slots) {
            if (slot.address != 0) {
                heap.Release(slot.address);
            }
        }
        if (ok && heap.InUse() != 0) {
            ok = false;
            detail = detail::Format("leak: %u bytes still in use", heap.InUse());
        }
        report.Check("heap.stress", ok, detail);
    }

    std::string error;
    auto lib = loader.Load(guest_lib::kGuestLibImage, guest_lib::kGuestLibSize, kLibBase, &error);
    if (!lib) {
        report.Fail("elf.load", error);
        return finish();
    }
    report.Pass("elf.load", detail::Format("%s, %u bytes, %u relocations at 0x%08x",
                                           lib->soname.c_str(), lib->image_size,
                                           lib->relocation_count, lib->base));

    if (!loader.RunInitializers(machine, *lib, &error)) {
        report.Fail("elf.init_array", error);
    } else {
        report.Pass("elf.init_array", "constructors ran");
    }

    const auto call_in = [&](const LoadedLibrary& library, const char* name,
                             std::initializer_list<std::uint32_t> args) -> std::uint32_t {
        const std::uint32_t address = loader.Sym(library, name);
        if (address == 0) {
            report.Fail(std::string("symbol.") + name, "not exported");
            return 0;
        }
        // LastError is sticky by design (a caller that runs several entries
        // decides when to forget one), so it has to be cleared here: otherwise
        // one faulting call reports itself under the name of every call after it.
        machine.ClearError();
        const std::uint32_t value = machine.CallFunction(address, args);
        if (!machine.LastError().empty()) {
            report.Fail(std::string("call.") + name, machine.LastError());
        }
        return value;
    };
    const auto call = [&](const char* name, std::initializer_list<std::uint32_t> args) {
        return call_in(*lib, name, args);
    };

    const std::uint32_t add = call("lib_add", {2, 3});
    report.Check("call.add", add == 5, detail::Format("lib_add(2,3)=%u", add));

    const std::uint32_t mul = call("lib_mul", {6, 7});
    report.Check("call.mul", mul == 42, detail::Format("lib_mul(6,7)=%u", mul));

    const std::uint32_t fib = call("lib_fib", {20});
    report.Check("call.fib", fib == 6765, detail::Format("lib_fib(20)=%u", fib));

    const std::uint32_t data = call("lib_data_sum", {4});
    report.Check("call.data", data == 10, detail::Format("lib_data_sum(4)=%u", data));

    const std::uint32_t indirect_add = call("lib_call_table", {3, 4, 0});
    report.Check("call.reloc_add", indirect_add == 7,
                 detail::Format("lib_call_table(3,4,0)=%u (RELATIVE pointer)", indirect_add));

    const std::uint32_t indirect_mul = call("lib_call_table", {3, 4, 1});
    report.Check("call.reloc_mul", indirect_mul == 12,
                 detail::Format("lib_call_table(3,4,1)=%u", indirect_mul));

    const std::uint32_t ctor = call("lib_ctor_value", {});
    report.Check("call.ctor", ctor == 42, detail::Format("lib_ctor_value()=%u (constructor)", ctor));

    const std::uint32_t name_len = call("lib_name_len", {1});
    report.Check("call.rodata", name_len == 3, detail::Format("lib_name_len(1)=%u", name_len));

    // The remaining cases write fixture files next to a writable temp path.
    std::string temp_path;
    {
        std::vector<std::string> candidates;
        const char* environment = std::getenv("TMPDIR");
        if (environment != nullptr && environment[0] != '\0') {
            candidates.emplace_back(environment);
        }
        candidates.emplace_back("/data/local/tmp");

        for (const std::string& directory : candidates) {
            const std::string candidate = directory + "/armbat-loader-test.bin";
            std::FILE* probe = std::fopen(candidate.c_str(), "wb");
            if (probe != nullptr) {
                std::fclose(probe);
                std::remove(candidate.c_str());
                temp_path = candidate;
                break;
            }
        }
    }
    if (temp_path.empty()) {
        report.Fail("loader.tempdir", "no writable directory for the fixture tests");
        return finish();
    }

    // --- An APK, read the way the container will read it ---------------------
    {
        const std::string directory = temp_path.substr(0, temp_path.find_last_of('/'));
        const std::string apk_path = directory + "/armbat-fixture.apk";
        const std::string lib_path = directory + "/armbat-apk-lib.so";

        std::FILE* apk_file = std::fopen(apk_path.c_str(), "wb");
        bool written = false;
        if (apk_file != nullptr) {
            written = std::fwrite(guest_apk_fixture::kTestApkImage, 1,
                                  guest_apk_fixture::kTestApkSize,
                                  apk_file) == guest_apk_fixture::kTestApkSize;
            std::fclose(apk_file);
        }

        GuestApk apk;
        std::string apk_error;
        const bool opened = written && apk.Open(apk_path, &apk_error);
        report.Check("apk.open", opened,
                     opened ? detail::Format("%zu entries in %s", apk.Entries().size(),
                                             apk_path.c_str())
                            : (written ? apk_error : "could not write the fixture"));

        if (opened) {
            const std::vector<std::string> native = apk.NativeLibraries();
            const bool has_both = native.size() == 2 &&
                                  native[0] == "libguesttest.so" &&
                                  native[1] == "libguesttest_dep.so";
            report.Check("apk.armeabi_v7a", has_both,
                         detail::Format("%zu arm32 libraries: %s", native.size(),
                                        native.size() == 2
                                            ? (native[0] + ", " + native[1]).c_str()
                                            : ""));
											
            // AAsset_openFileDescriptor can expose stored APK entries directly,
            // but must reject compressed entries rather than returning a range
            // containing deflated bytes.
            {
                constexpr char kAssetContents[] = "asset fd fixture\n";
                std::uint64_t asset_start = 0;
                std::uint64_t asset_length = 0;
                std::string fd_error;
                const int asset_fd = apk.OpenAssetFileDescriptor(
                    "fd/stored.txt", &asset_start, &asset_length, &fd_error);
                char asset_contents[sizeof(kAssetContents)]{};
                const bool read_asset = asset_fd >= 0 && asset_length == sizeof(kAssetContents) - 1 &&
                    ::pread(asset_fd, asset_contents, asset_length,
                            static_cast<off_t>(asset_start)) ==
                        static_cast<ssize_t>(asset_length) &&
                    std::memcmp(asset_contents, kAssetContents, asset_length) == 0;
                if (asset_fd >= 0) ::close(asset_fd);
                report.Check("apk.asset_fd_stored", read_asset,
                             read_asset ? "stored asset read through duplicated APK fd"
                                        : (fd_error.empty() ? "stored asset fd read failed" : fd_error));

                std::uint64_t compressed_start = 0;
                std::uint64_t compressed_length = 0;
                std::string compressed_error;
                const int compressed_fd = apk.OpenAssetFileDescriptor(
                    "fd/compressed.txt", &compressed_start, &compressed_length,
                    &compressed_error);
                if (compressed_fd >= 0) ::close(compressed_fd);
                report.Check("apk.asset_fd_compressed", compressed_fd < 0,
                             compressed_fd < 0 ? "compressed asset rejected for direct fd access"
                                               : "compressed asset unexpectedly returned a descriptor");
            }

            // The arm64 entry must not be mistaken for a guest library.
            const auto* arm64 = apk.Find("lib/arm64-v8a/libguesttest.so");
            report.Check("apk.abi_filter", arm64 != nullptr && native.size() == 2,
                         arm64 != nullptr ? "arm64 entry present but not selected"
                                          : "arm64 entry missing from the fixture");

            std::string extract_error;
            const bool extracted =
                apk.Extract("lib/armeabi-v7a/libguesttest.so", lib_path, &extract_error);
            report.Check("apk.extract", extracted,
                         extracted ? detail::Format("extracted to %s", lib_path.c_str())
                                   : extract_error);

            if (extracted) {
                std::string apk_load_error;
                std::vector<std::uint8_t> image;
                {
                    std::ifstream file(lib_path, std::ios::binary);
                    image.assign(std::istreambuf_iterator<char>(file),
                                 std::istreambuf_iterator<char>());
                }
                auto from_apk =
                    loader.Load(image.data(), image.size(), 0x03100000, &apk_load_error);
                if (!from_apk) {
                    report.Fail("apk.load", apk_load_error);
                } else {
                    const std::uint32_t sum = call_in(*from_apk, "lib_add", {2, 3});
                    report.Check("apk.call", sum == 5,
                                 detail::Format("lib_add(2,3) from the extracted entry = %u",
                                                sum));
                }
            }

            // An archive from before the v7a ABI existed: the libraries are in
            // lib/armeabi and must load all the same. The empty lib/armeabi-v7a/
            // entry in the fixture is what Android packages when an application
            // has no v7a code, and it must not win over the real directory.
            {
                const std::string legacy_path = directory + "/armbat-fixture-armeabi.apk";
                std::FILE* legacy_file = std::fopen(legacy_path.c_str(), "wb");
                bool legacy_written = false;
                if (legacy_file != nullptr) {
                    legacy_written =
                        std::fwrite(guest_apk_armeabi::kTestApkImage, 1,
                                    guest_apk_armeabi::kTestApkSize,
                                    legacy_file) == guest_apk_armeabi::kTestApkSize;
                    std::fclose(legacy_file);
                }
                GuestApk legacy;
                std::string legacy_error;
                const bool legacy_opened = legacy_written && legacy.Open(legacy_path, &legacy_error);
                const std::vector<std::string> legacy_native =
                    legacy_opened ? legacy.NativeLibraries() : std::vector<std::string>();
                const bool legacy_selected =
                    legacy_opened && legacy.AbiDirectory() == "lib/armeabi/" &&
                    legacy_native.size() == 2 && legacy_native[0] == "libguesttest.so" &&
                    legacy_native[1] == "libguesttest_dep.so";
                report.Check("apk.armeabi", legacy_selected,
                             legacy_opened ? detail::Format("abi %s, %zu arm32 libraries",
                                                            legacy.AbiDirectory().c_str(),
                                                            legacy_native.size())
                                           : (legacy_written ? legacy_error
                                                             : "could not write the fixture"));
                if (legacy_selected) {
                    std::vector<GuestApk::ExtractedNative> legacy_files;
                    std::string legacy_extract_error;
                    const bool legacy_extracted = legacy.ExtractNativeLibraries(
                        directory + "/legacy", &legacy_files, &legacy_extract_error);
                    report.Check("apk.armeabi_extract",
                                 legacy_extracted && legacy_files.size() == 2,
                                 legacy_extracted
                                     ? detail::Format("%zu libraries extracted from lib/armeabi",
                                                      legacy_files.size())
                                     : legacy_extract_error);
                }
                std::remove(legacy_path.c_str());
            }

            for (const std::string& name : native) {
                std::remove((directory + "/" + name).c_str());
            }
        }

        std::remove(apk_path.c_str());
        std::remove(lib_path.c_str());
    }

    // --- Negative cases -----------------------------------------------------
    {
        std::string load_error;
        const auto truncated = loader.Load(guest_lib::kGuestLibImage, 16, kLibBase, &load_error);
        report.Check("elf.reject_truncated", !truncated && !load_error.empty(),
                     truncated ? "truncated image was accepted" : load_error);
    }
    {
        std::vector<std::uint8_t> corrupted(guest_lib::kGuestLibImage,
                                            guest_lib::kGuestLibImage + guest_lib::kGuestLibSize);
        // e_machine at offset 18, little-endian.
        corrupted[18] = 0xB7;
        corrupted[19] = 0x00;
        std::string load_error;
        const auto wrong = loader.Load(corrupted.data(), corrupted.size(), kLibBase + 0x00100000, &load_error);
        report.Check("elf.reject_machine", !wrong && !load_error.empty(),
                     wrong ? "wrong machine was accepted" : load_error);
    }
    {
        std::string load_error;
        const auto missing = loader.Load(guest_lib_missing::kMissingLibImage,
                                         guest_lib_missing::kMissingLibSize,
                                         kLibBase + 0x00200000, &load_error);
        const bool named = load_error.find("missing_external") != std::string::npos;
        report.Check("elf.reject_import", !missing && named,
                     missing ? "unresolved import was accepted" : load_error);
    }

    return finish();
}

}  // namespace armbat
