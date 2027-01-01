add_library(armbat_core STATIC
    src/armbat/version.cpp
    src/bionic/bionic_boot.cpp
    src/bionic/guest_properties.cpp
    src/bionic/guest_sysroot.cpp
    src/bionic/kernel_helpers.cpp
    src/cpu/guest_arena.cpp
    src/cpu/a32_machine.cpp
    src/debug/debug_core.cpp
    src/debug/debug_server.cpp
    src/heap/guest_heap.cpp
    src/hle/hle.cpp
    src/hle/guest_stdio.cpp
    src/hle/guest_pthread.cpp
    src/hle/guest_extra.cpp
    src/hle/guest_android.cpp
    src/hle/guest_opensles.cpp
    src/hle/guest_input.cpp
    src/hle/guest_sensors.cpp
    src/hle/guest_gles.cpp
    src/hle/guest_gles_helpers.cpp
    src/hle/generated/guest_gles_auto_0.cpp
    src/hle/generated/guest_gles_auto_1.cpp
    src/hle/generated/guest_gles_auto_2.cpp
    src/hle/generated/guest_gles_auto_3.cpp
    src/hle/generated/guest_gles_auto_4.cpp
    src/hle/generated/guest_gles_auto_5.cpp
    src/hle/generated/guest_gles_auto_6.cpp
    src/hle/generated/guest_gles_auto_7.cpp
    src/hle/guest_pvrtc.cpp
    src/hle/guest_s3tc.cpp
    src/hle/image_enhance.cpp
    src/hle/frame_diagnostics.cpp
    src/hle/perf_stats.cpp
    src/hle/smaa_tables.cpp
    src/kernel/guest_kernel.cpp
    src/kernel/read_window.cpp
    src/kernel/guest_signal.cpp
    src/kernel/guest_timer.cpp
    src/kernel/guest_memory.cpp
    src/kernel/guest_modules.cpp
    src/loader/dynamic_loader.cpp
    src/loader/elf32_loader.cpp
    src/loader/elf32_sections.cpp
    src/loader/guest_apk.cpp
    src/loader/relocations.cpp
    src/jni/jni_bridge.cpp
    src/runtime/crash_handler.cpp
    src/runtime/handles.cpp
    src/runtime/log.cpp
    src/runtime/symbolizer.cpp
    src/runtime/guest_container.cpp
    src/runtime/guest_dex.cpp
)

# Gradle passes the APK's versionName/versionCode so the number has one owner;
# the defaults keep a bare `cmake --preset arm64` build working.
set(ARMBAT_VERSION_NAME "0.0.0" CACHE STRING "Version name reported by the runtime")
set(ARMBAT_VERSION_CODE 0 CACHE STRING "Version code reported by the runtime")
file(MAKE_DIRECTORY "${CMAKE_BINARY_DIR}/generated/armbat")
configure_file(version.h.in "${CMAKE_BINARY_DIR}/generated/armbat/version_config.h" @ONLY)

target_include_directories(armbat_core PUBLIC include "${CMAKE_BINARY_DIR}/generated")
# Dynarmic's headers are part of our own public headers; z/log/OpenSLES/android are
# implementation details and must not leak into every consumer. libandroid is where
# the real AAssetManager lives: the container forwards assets to it instead of
# reading the archive itself.
target_link_libraries(armbat_core PUBLIC dynarmic)
# The A32 translation hook uses Dynarmic's IR headers.
target_include_directories(armbat_core SYSTEM PRIVATE "${Boost_INCLUDE_DIR}")
target_link_libraries(armbat_core PRIVATE merry::mcl fmt::fmt)
target_link_libraries(armbat_core PRIVATE z log OpenSLES android armbat_warnings)
target_compile_features(armbat_core PUBLIC cxx_std_20)
# The container is linked into one image whose only dynamic entry points are the
# JNI functions, so dead code and the symbol table can be trimmed at link time.
target_compile_options(armbat_core PRIVATE
    -ffunction-sections -fdata-sections -fvisibility=hidden)
add_dependencies(armbat_core guest_unwind guest_sysroot)

# The profiler is a build-time switch, not a runtime one: with it off the zones
# are the identity and the client is not compiled at all, so a release APK has
# nothing to disable. A Debug build gets it on by default, because that is the
# build used to look into startup behaviour; TRACY_ON_DEMAND keeps it free of
# cost until a profiler actually connects.
if(CMAKE_BUILD_TYPE STREQUAL "Debug")
    set(_armbat_tracy_default ON)
else()
    set(_armbat_tracy_default OFF)
endif()
option(ARMBAT_TRACY "Compile the Tracy profiler client into the container"
       ${_armbat_tracy_default})
unset(_armbat_tracy_default)
if(ARMBAT_TRACY)
    set(_armbat_tracy "${CMAKE_CURRENT_SOURCE_DIR}/../third_party/tracy/public")
    target_sources(armbat_core PRIVATE "${_armbat_tracy}/TracyClient.cpp")
    target_include_directories(armbat_core PUBLIC "${_armbat_tracy}")
    target_compile_definitions(armbat_core PUBLIC
        ARMBAT_TRACY=1 TRACY_ENABLE TRACY_ON_DEMAND)
endif()

# --- Guest toolchain ---------------------------------------------------------
# The container and the ARMv7 images it loads come from one NDK: the guest code
# is built by the same clang, driven with an explicit --target.
find_package(Python3 3.8 COMPONENTS Interpreter REQUIRED)

get_filename_component(_tool_dir "${CMAKE_C_COMPILER}" DIRECTORY)
set(_objcopy "${_tool_dir}/llvm-objcopy${CMAKE_EXECUTABLE_SUFFIX}")
set(_nm "${_tool_dir}/llvm-nm${CMAKE_EXECUTABLE_SUFFIX}")
set(_strip "${_tool_dir}/llvm-strip${CMAKE_EXECUTABLE_SUFFIX}")
if(CMAKE_OBJCOPY)
    set(_objcopy "${CMAKE_OBJCOPY}")
endif()
if(CMAKE_NM)
    set(_nm "${CMAKE_NM}")
endif()
if(CMAKE_STRIP)
    set(_strip "${CMAKE_STRIP}")
endif()

# API 21 matches the ARMv7 sysroot the guest runs on (see runtime/sysroot).
set(ARMBAT_GUEST_TRIPLE armv7a-linux-androideabi21)
set(ARMBAT_GUEST_ARCH_FLAGS
    "--target=${ARMBAT_GUEST_TRIPLE}"
    "-march=armv7-a"
    "-mfpu=neon"
    "-mfloat-abi=softfp"
)
# Linked against no libc: every import stays unresolved on purpose.
set(ARMBAT_GUEST_BARE_FLAGS ${ARMBAT_GUEST_ARCH_FLAGS}
    "-O2"
    "-fPIC"
    "-shared"
    "-nostdlib"
    "-fno-exceptions"
    "-fno-asynchronous-unwind-tables"
    "-fno-unwind-tables"
    "-Wl,--build-id=none"
)
# Normally linked: keeps libc.so/libdl.so in DT_NEEDED and calls bionic instead
# of raw syscalls.
set(ARMBAT_GUEST_LINKED_FLAGS ${ARMBAT_GUEST_ARCH_FLAGS}
    "-O2"
    "-fPIC"
    "-shared"
    "-Wl,--build-id=none"
)

set(_guest_lib_dir "${CMAKE_BINARY_DIR}/guest")

# Embedding turns a guest image into a C array inside the container, so neither
# the APK nor the CLI has to ship guest files next to the binary.
function(armbat_embed_binary input output namespace name)
    add_custom_command(
        OUTPUT "${output}"
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/gen_embedded_binary.py"
                --input "${input}" --output "${output}"
                --namespace "armbat::${namespace}" --name "${name}"
        DEPENDS "${input}" "${PROJECT_SOURCE_DIR}/tools/gen_embedded_binary.py"
        COMMENT "Embedding ${name}"
        VERBATIM
    )
endfunction()

# Compile one ARMv7 module with the guest flags and strip its debug info. The
# extra arguments are additional inputs: objects or libraries to link against.
function(armbat_guest_module output soname source compiler flags)
    add_custom_command(
        OUTPUT "${output}"
        COMMAND "${CMAKE_COMMAND}" -E make_directory "${_guest_lib_dir}"
        COMMAND "${compiler}" ${flags} "-Wl,-soname,${soname}" "${source}" ${ARGN}
                -o "${output}"
        COMMAND "${_strip}" --strip-debug "${output}"
        DEPENDS "${source}" ${ARGN}
        COMMENT "Building ${soname}"
        VERBATIM
    )
endfunction()

# --- Guest ARMv7 blob --------------------------------------------------------
set(_guest_blob "${CMAKE_BINARY_DIR}/generated/guest_blob.h")

add_custom_command(
    OUTPUT "${_guest_blob}"
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/gen_guest_blob.py"
            --clang "${CMAKE_C_COMPILER}"
            --objcopy "${_objcopy}"
            --nm "${_nm}"
            --source "${PROJECT_SOURCE_DIR}/tests/guest/guest_functions.c"
            --out "${_guest_blob}"
    DEPENDS
        "${PROJECT_SOURCE_DIR}/tests/guest/guest_functions.c"
        "${PROJECT_SOURCE_DIR}/tools/gen_guest_blob.py"
    COMMENT "Generating ARMv7 guest blob"
    VERBATIM
)

add_custom_target(guest_blob DEPENDS "${_guest_blob}")

# --- Selftest suites (guest blob and guest libraries consumers) --------------
# Cross-compiled for the device: they run over adb, not through CTest.
add_library(armbat_selftest STATIC
    src/selftest/jit_selftest.cpp
    src/selftest/loader_selftest.cpp
    src/selftest/guest_arena_selftest.cpp
    "${PROJECT_SOURCE_DIR}/tests/guest/host_baseline.c"
)

target_include_directories(armbat_selftest PRIVATE
    "${CMAKE_BINARY_DIR}/generated"
    "${PROJECT_SOURCE_DIR}/tests/guest"
)
target_link_libraries(armbat_selftest PUBLIC armbat_core PRIVATE armbat_warnings)
target_compile_features(armbat_selftest PUBLIC cxx_std_20)
add_dependencies(armbat_selftest guest_blob)

# The native baseline must differ from the guest only in ISA, not in
# auto-vectorization, otherwise the ratio measures the compiler.
set_source_files_properties(
    "${PROJECT_SOURCE_DIR}/tests/guest/host_baseline.c"
    PROPERTIES COMPILE_OPTIONS "-fno-vectorize;-fno-slp-vectorize"
)

# --- JNI surface (APK harness) -----------------------------------------------
# The suites drag their fixtures (guest libraries, test APKs, libc++) into the
# shipped image and into every native build, and nothing in the app calls
# runSelfTest(); keep them out of the APK unless asked.
option(ARMBAT_SELFTEST_IN_APK "Embed the selftest suites and fixtures in the APK" OFF)

add_library(armbat_jni SHARED src/jni/armbat_jni.cpp src/jni/armbat_container.cpp)
target_link_libraries(armbat_jni PRIVATE armbat_core log armbat_warnings)
target_compile_options(armbat_jni PRIVATE
    -ffunction-sections -fdata-sections -fvisibility=hidden)
# The F-Droid build and the developer build have to be byte identical. The
# linker would otherwise embed a build-id derived from the link inputs, which
# differ between the two build trees.
set(ARMBAT_REPRODUCIBLE_LINK_OPTIONS -Wl,--build-id=none)
target_link_options(armbat_jni PRIVATE -Wl,--gc-sections ${ARMBAT_REPRODUCIBLE_LINK_OPTIONS})
if(ARMBAT_SELFTEST_IN_APK)
    target_link_libraries(armbat_jni PRIVATE armbat_selftest)
    target_compile_definitions(armbat_jni PRIVATE ARMBAT_SELFTEST_IN_APK=1)
endif()

# An archive that only ships armeabi-v7a still calls System.loadLibrary, and the
# loader has to find a file for the name. This is that file: empty on purpose.
add_library(guestsdk SHARED src/jni/guestsdk.cpp)
target_link_libraries(guestsdk PRIVATE armbat_warnings)
target_link_options(guestsdk PRIVATE ${ARMBAT_REPRODUCIBLE_LINK_OPTIONS})

# NVIDIA ports link libnvsi.so against the trust-zone wrapper their system image
# ships. Without that file a device cannot load the archive's libraries at all,
# and the linker stops at the dependency, so the container carries the entry
# points and they report that the secure world is not there.
add_library(tsec_wrapper SHARED src/runtime/tsec_wrapper.c)
target_link_libraries(tsec_wrapper PRIVATE armbat_warnings)
target_link_options(tsec_wrapper PRIVATE ${ARMBAT_REPRODUCIBLE_LINK_OPTIONS})
# The build only runs the targets the JNI library pulls in, so the stub is
# attached to it: a library nothing depends on is configured but never linked.
add_dependencies(armbat_jni tsec_wrapper)

# --- ARMv7 unwinder ----------------------------------------------------------
# ARM EHABI needs a real `_Unwind_*` implementation for C++ exceptions. bionic
# carries one inside libc.so; the container has to carry its own, because a
# guest image links against the platform and finds ours instead.
# The clang directory is versioned (clang/NN), so it is discovered, not assumed.
file(GLOB _ndk_unwind_candidates
    "${_tool_dir}/../lib/clang/*/lib/linux/arm/libunwind.a")
if(NOT _ndk_unwind_candidates)
    message(FATAL_ERROR
        "libunwind.a not found under ${_tool_dir}/../lib/clang: the NDK layout changed")
endif()
list(SORT _ndk_unwind_candidates)
list(GET _ndk_unwind_candidates -1 _ndk_unwind)

set(_guest_unwind_so "${_guest_lib_dir}/libarmbat_unwind.so")
set(_guest_unwind_header "${CMAKE_BINARY_DIR}/generated/guest_unwind.h")

add_custom_command(
    OUTPUT "${_guest_unwind_so}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_guest_lib_dir}"
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/build_unwind.py"
            --clang "${CMAKE_C_COMPILER}"
            --objcopy "${_objcopy}"
            --nm "${_nm}"
            --archive "${_ndk_unwind}"
            --out "${_guest_unwind_so}"
    DEPENDS "${_ndk_unwind}" "${PROJECT_SOURCE_DIR}/tools/build_unwind.py"
    COMMENT "Building ARMv7 unwinder"
    VERBATIM
)

armbat_embed_binary("${_guest_unwind_so}" "${_guest_unwind_header}"
    guest_unwind kUnwind)

add_custom_target(guest_unwind DEPENDS "${_guest_unwind_header}")

# --- Guest resolver shim -----------------------------------------------------
# bionic resolves a hostname through netd, and the container has no netd. The
# shim exports getaddrinfo() and asks the container instead (one private trap),
# which makes a server address a player typed work the way it does on a device.
set(_guest_net_so "${_guest_lib_dir}/libarmbat_net.so")
# The resolver must interpose libc's getaddrinfo() for later-loaded game
# libraries. Mark it global in the ELF so its exports are visible to later loads
# without relying on the runtime linker's handling of RTLD_GLOBAL.
set(_guest_net_flags ${ARMBAT_GUEST_LINKED_FLAGS} "-Wl,-z,global")
armbat_guest_module("${_guest_net_so}" "libarmbat_net.so"
    "${PROJECT_SOURCE_DIR}/runtime/guest/net.c"
    "${CMAKE_C_COMPILER}" "${_guest_net_flags}")

set(_guest_net_header "${CMAKE_BINARY_DIR}/generated/guest_net.h")
armbat_embed_binary("${_guest_net_so}" "${_guest_net_header}" guest_net kNet)

add_custom_target(guest_net DEPENDS "${_guest_net_header}")
add_dependencies(armbat_core guest_net)

# --- Guest property shim -----------------------------------------------------
# The guest's bionic has no property area to read (see guest_properties.cpp), so
# the names it asks for are answered by the container. Like the resolver, the
# library is loaded ahead of the application and marked global, so libraries the
# game loads later bind their property reads to it.
set(_guest_props_so "${_guest_lib_dir}/libarmbat_props.so")
set(_guest_props_flags ${ARMBAT_GUEST_LINKED_FLAGS} "-Wl,-z,global")
armbat_guest_module("${_guest_props_so}" "libarmbat_props.so"
    "${PROJECT_SOURCE_DIR}/runtime/guest/props.c"
    "${CMAKE_C_COMPILER}" "${_guest_props_flags}")

set(_guest_props_header "${CMAKE_BINARY_DIR}/generated/guest_props.h")
armbat_embed_binary("${_guest_props_so}" "${_guest_props_header}" guest_props kProps)

add_custom_target(guest_props DEPENDS "${_guest_props_header}")
add_dependencies(armbat_core guest_props)

# --- Guest legacy stdio bridge ---------------------------------------------
# Some old applications carry their own copy of bionic stdio, which reads the
# 32-bit seek callback from __sFILE+0x28. Current libc leaves that slot empty
# and keeps the 64-bit callback in the FILE extension. The shim wraps stream
# creation and fills the legacy slot; global so libraries loaded later bind
# their fopen() here.
set(_guest_stdio_so "${_guest_lib_dir}/libarmbat_stdio.so")
set(_guest_stdio_flags ${ARMBAT_GUEST_LINKED_FLAGS} "-Wl,-z,global")
armbat_guest_module("${_guest_stdio_so}" "libarmbat_stdio.so"
    "${PROJECT_SOURCE_DIR}/runtime/guest/stdio.c"
    "${CMAKE_C_COMPILER}" "${_guest_stdio_flags}")

set(_guest_stdio_header "${CMAKE_BINARY_DIR}/generated/guest_stdio.h")
armbat_embed_binary("${_guest_stdio_so}" "${_guest_stdio_header}" guest_stdio kStdio)

add_custom_target(guest_stdio DEPENDS "${_guest_stdio_header}")
add_dependencies(armbat_core guest_stdio)

# --- Guest API 26 compatibility shim ----------------------------------------
# The API 24 guest libc lacks these symbols; the global shim satisfies dlopen.
set(_guest_compat_so "${_guest_lib_dir}/libarmbat_compat.so")
set(_guest_compat_flags ${ARMBAT_GUEST_LINKED_FLAGS} "-Wl,-z,global")
armbat_guest_module("${_guest_compat_so}" "libarmbat_compat.so"
    "${PROJECT_SOURCE_DIR}/runtime/guest/compat.c"
    "${CMAKE_C_COMPILER}" "${_guest_compat_flags}")

set(_guest_compat_header "${CMAKE_BINARY_DIR}/generated/guest_compat.h")
armbat_embed_binary("${_guest_compat_so}" "${_guest_compat_header}" guest_compat kCompat)

add_custom_target(guest_compat DEPENDS "${_guest_compat_header}")
add_dependencies(armbat_core guest_compat)

# --- Guest bionic sysroot ----------------------------------------------------
# The guest runs the real Android userland: the linker from the ARMv7 system
# image plus the libc/libm/libdl family it loads. The files are extracted from
# an official SDK image at build time; they are embedded so the runtime does not
# depend on an asset pipeline or on the APK carrying them.
set(_sysroot_dir "${PROJECT_SOURCE_DIR}/runtime/sysroot/armeabi-v7a")
if(NOT EXISTS "${_sysroot_dir}/bin/linker")
    message(FATAL_ERROR
        "Guest sysroot is missing. Run runtime/sysroot/tools/fetch-sysroot.sh "
        "(Windows: runtime/sysroot/tools/fetch-sysroot.ps1) before building.")
endif()

set(_sysroot_boot "${CMAKE_BINARY_DIR}/guest/armbat_boot")
set(_crt_dir "${_tool_dir}/../sysroot/usr/lib/arm-linux-androideabi/21")

add_custom_command(
    OUTPUT "${_sysroot_boot}"
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_guest_lib_dir}"
    COMMAND "${CMAKE_C_COMPILER}" ${ARMBAT_GUEST_ARCH_FLAGS}
            "-O2"
            "-fPIE"
            "-nostdlib"
            "-Wl,-pie"
            "-Wl,--dynamic-linker=/system/bin/linker"
            "-Wl,--build-id=none"
            "-Wl,-z,nocopyreloc"
            "${_crt_dir}/crtbegin_dynamic.o"
            "${PROJECT_SOURCE_DIR}/runtime/guest/boot.c"
            "${_sysroot_dir}/lib/libc.so"
            "${_sysroot_dir}/lib/libdl.so"
            "${_crt_dir}/crtend_android.o"
            "-o" "${_sysroot_boot}"
    DEPENDS
        "${PROJECT_SOURCE_DIR}/runtime/guest/boot.c"
        "${_crt_dir}/crtbegin_dynamic.o"
    COMMENT "Building the guest bionic boot program"
    VERBATIM
)

# One embedded image per file, named after the guest path it serves.
set(_sysroot_embeds
    "linker:bin/linker:sysroot_linker:kLinker"
    "libc:lib/libc.so:sysroot_libc:kLibc"
    "libm:lib/libm.so:sysroot_libm:kLibm"
    "libdl:lib/libdl.so:sysroot_libdl:kLibdl"
    "libstdcxx:lib/libstdc++.so:sysroot_libstdcpp:kLibstdcpp"
    "libz:lib/libz.so:sysroot_libz:kLibz"
    # AOSP C++ runtime and the utility library that older launchers list in
    # DT_NEEDED; libcutils itself needs libc++, so the two travel together.
    "libcxx:lib/libc++.so:sysroot_libcxx:kLibcxx"
    "libcutils:lib/libcutils.so:sysroot_libcutils:kLibcutils"
    "libsonivox:lib/libsonivox.so:sysroot_libsonivox:kLibsonivox"
    "libcrypto:lib/libcrypto.so:sysroot_libcrypto:kLibcrypto"
    "libssl:lib/libssl.so:sysroot_libssl:kLibssl"
)

set(_sysroot_header_list "")
foreach(_entry IN LISTS _sysroot_embeds)
    string(REPLACE ":" ";" _parts "${_entry}")
    list(GET _parts 0 _key)
    list(GET _parts 1 _rel)
    list(GET _parts 2 _ns)
    list(GET _parts 3 _name)
    set(_header "${CMAKE_BINARY_DIR}/generated/${_ns}.h")
    armbat_embed_binary("${_sysroot_dir}/${_rel}" "${_header}" "${_ns}" "${_name}")
    list(APPEND _sysroot_header_list "${_header}")
endforeach()

set(_boot_header "${CMAKE_BINARY_DIR}/generated/guest_boot.h")
armbat_embed_binary("${_sysroot_boot}" "${_boot_header}" guest_boot kBoot)

add_custom_target(guest_sysroot DEPENDS ${_sysroot_header_list} "${_boot_header}")

# --- Guest platform shims ----------------------------------------------------
# A game links against libEGL, libGLESv2, libGLESv3, libandroid, liblog, libOpenSLES and
# friends. The device's implementations cannot run here (they talk to real
# drivers), so the container answers those APIs itself. The guest still has to
# load a library with that name and resolve every imported symbol, so each shim
# exports the platform's own API surface - taken from the NDK's API-24 stub
# library - as trampolines that trap into the HLE registry by symbol name.
# libtsec_wrapper is a vendor image, not part of AOSP: its surface is fixed in
# the generator, because no NDK stub carries it.
set(_shim_work "${CMAKE_BINARY_DIR}/shims")
set(_shim_libraries
    libEGL libGLESv1_CM libGLESv2 libGLESv3 libandroid libjnigraphics liblog libOpenSLES libart
    libdvm libart-compiler libtsec_wrapper libutils)
set(_shim_outputs "")
# The generator reads the NDK stubs; a re-installed NDK has to rebuild the shims.
set(_shim_stub_deps "")
foreach(_library IN LISTS _shim_libraries)
    list(APPEND _shim_outputs "${_shim_work}/lib/${_library}.so")
    file(GLOB _stubs
        "${ANDROID_NDK}/toolchains/llvm/prebuilt/*/sysroot/usr/lib/arm-linux-androideabi/24/${_library}.so")
    list(APPEND _shim_stub_deps ${_stubs})
endforeach()
add_custom_command(
    OUTPUT ${_shim_outputs}
    COMMAND "${CMAKE_COMMAND}" -E make_directory "${_shim_work}/lib"
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/gen_platform_shims.py"
            --ndk "${ANDROID_NDK}" --out "${_shim_work}" ${_shim_libraries}
    DEPENDS "${PROJECT_SOURCE_DIR}/tools/gen_platform_shims.py"
            "${PROJECT_SOURCE_DIR}/tools/gl.xml" ${_shim_stub_deps}
    COMMENT "Building the guest platform shim libraries"
    VERBATIM
)
add_custom_target(guest_shims DEPENDS ${_shim_outputs})

# One embedded image per shim, so the runtime carries them inside the JNI
# library and writes them into the guest sysroot on first launch.
set(_shim_embeds
    "libEGL:libegl:kEgl"
    "libGLESv1_CM:libglesv1:kGlesv1"
    "libGLESv2:libglesv2:kGlesv2"
    "libGLESv3:libglesv3:kGlesv3"
    "libandroid:libandroid:kAndroid"
    "libjnigraphics:libjnigraphics:kJnigraphics"
    "liblog:liblog:kLog"
    "libOpenSLES:libopensles:kOpensles"
    "libart:libart:kArt"
    "libdvm:libdvm:kDvm"
    "libart-compiler:libart_compiler:kArtCompiler"
    "libtsec_wrapper:libtsec_wrapper:kTsec"
    "libutils:libutils:kUtils"
)
set(_shim_header_list "")
foreach(_entry IN LISTS _shim_embeds)
    string(REPLACE ":" ";" _parts "${_entry}")
    list(GET _parts 0 _library)
    list(GET _parts 1 _stem)
    list(GET _parts 2 _name)
    set(_header "${CMAKE_BINARY_DIR}/generated/shim_${_stem}.h")
    armbat_embed_binary("${_shim_work}/lib/${_library}.so" "${_header}" shims "${_name}")
    list(APPEND _shim_header_list "${_header}")
endforeach()
add_custom_target(guest_shim_headers DEPENDS ${_shim_header_list})
add_dependencies(armbat_core guest_shim_headers)

# --- Guest worker stub -------------------------------------------------------
# Platform threads (ART) cannot hold an ARM frame: their registers, stack and
# TLS are the host's, and two of them can be in guest code at once. This stub
# gives the container real guest threads to run such a call on -- see
# runtime/guest/attach.c and GuestContainer::RunOnGuestWorker.
set(_guest_attach_so "${_guest_lib_dir}/libarmbat_attach.so")
set(_guest_attach_header "${CMAKE_BINARY_DIR}/generated/guest_attach.h")

armbat_guest_module("${_guest_attach_so}" libarmbat_attach.so
    "${PROJECT_SOURCE_DIR}/runtime/guest/attach.c"
    "${CMAKE_C_COMPILER}" "${ARMBAT_GUEST_LINKED_FLAGS}")
armbat_embed_binary("${_guest_attach_so}" "${_guest_attach_header}"
    guest_attach kAttach)

add_custom_target(guest_attach DEPENDS "${_guest_attach_header}")
add_dependencies(armbat_core guest_attach)

# --- ELF32 loader fixtures ---------------------------------------------------
# Consumed by the loader selftest only; the APK build never reaches them.
set(_guest_lib_so "${_guest_lib_dir}/libguesttest.so")
set(_guest_lib_missing_so "${_guest_lib_dir}/libguesttest_missing.so")
set(_guest_lib_dep_so "${_guest_lib_dir}/libguesttest_dep.so")
set(_guest_test_apk "${_guest_lib_dir}/armbat-test.apk")
set(_guest_test_apk_armeabi "${_guest_lib_dir}/armbat-test-armeabi.apk")
set(_guest_lib_header "${CMAKE_BINARY_DIR}/generated/guest_lib.h")
set(_guest_lib_missing_header "${CMAKE_BINARY_DIR}/generated/guest_lib_missing.h")
set(_guest_test_apk_header "${CMAKE_BINARY_DIR}/generated/guest_apk.h")
set(_guest_test_apk_armeabi_header "${CMAKE_BINARY_DIR}/generated/guest_apk_armeabi.h")

# Loader/ELF cases: a callable library, an unresolved import, and a library
# that depends on another one from the same APK.
armbat_guest_module("${_guest_lib_so}" libguesttest.so
    "${PROJECT_SOURCE_DIR}/tests/guest/native_lib.c"
    "${CMAKE_C_COMPILER}" "${ARMBAT_GUEST_BARE_FLAGS}")
armbat_embed_binary("${_guest_lib_so}" "${_guest_lib_header}" guest_lib kGuestLib)

armbat_guest_module("${_guest_lib_missing_so}" libguesttest_missing.so
    "${PROJECT_SOURCE_DIR}/tests/guest/native_lib_missing.c"
    "${CMAKE_C_COMPILER}" "${ARMBAT_GUEST_BARE_FLAGS}")
armbat_embed_binary("${_guest_lib_missing_so}" "${_guest_lib_missing_header}"
    guest_lib_missing kMissingLib)

# An application library that depends on another library from the same APK.
armbat_guest_module("${_guest_lib_dep_so}" libguesttest_dep.so
    "${PROJECT_SOURCE_DIR}/tests/guest/native_lib_dep.c"
    "${CMAKE_C_COMPILER}" "${ARMBAT_GUEST_BARE_FLAGS}" "${_guest_lib_so}")

add_custom_command(
    OUTPUT "${_guest_test_apk}"
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/make_test_apk.py"
            --library "${_guest_lib_so}" --extra-library "${_guest_lib_dep_so}"
            --output "${_guest_test_apk}"
    DEPENDS "${_guest_lib_so}" "${_guest_lib_dep_so}"
            "${PROJECT_SOURCE_DIR}/tools/make_test_apk.py"
    COMMENT "Building the APK fixture"
    VERBATIM
)
armbat_embed_binary("${_guest_test_apk}" "${_guest_test_apk_header}"
    guest_apk_fixture kTestApk)

# The same archive as Android packaged it before armeabi-v7a existed: the
# libraries live in lib/armeabi, and the container has to find them there.
add_custom_command(
    OUTPUT "${_guest_test_apk_armeabi}"
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/make_test_apk.py"
            --library "${_guest_lib_so}" --extra-library "${_guest_lib_dep_so}"
            --abi armeabi --output "${_guest_test_apk_armeabi}"
    DEPENDS "${_guest_lib_so}" "${_guest_lib_dep_so}"
            "${PROJECT_SOURCE_DIR}/tools/make_test_apk.py"
    COMMENT "Building the legacy-ABI APK fixture"
    VERBATIM
)
armbat_embed_binary("${_guest_test_apk_armeabi}" "${_guest_test_apk_armeabi_header}"
    guest_apk_armeabi kTestApk)

# The C tests that armbat-guest-tests runs inside a container.
set(_guest_tests_so "${_guest_lib_dir}/libguesttests.so")
set(_guest_tests_apk "${_guest_lib_dir}/guest-tests.apk")
armbat_guest_module("${_guest_tests_so}" libguesttest.so
    "${PROJECT_SOURCE_DIR}/tests/guest/timers.c"
    "${CMAKE_C_COMPILER}" "${ARMBAT_GUEST_LINKED_FLAGS};-lOpenSLES"
    "${PROJECT_SOURCE_DIR}/tests/guest/cpu.c"
    "${PROJECT_SOURCE_DIR}/tests/guest/open.c"
    "${PROJECT_SOURCE_DIR}/tests/guest/opensles.c"
    "${PROJECT_SOURCE_DIR}/tests/guest/stdio.c"
    "${PROJECT_SOURCE_DIR}/tests/guest/art_compiler.c")
add_custom_command(
    OUTPUT "${_guest_tests_apk}"
    COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/tools/make_test_apk.py"
            --library "${_guest_tests_so}" --output "${_guest_tests_apk}"
    DEPENDS "${_guest_tests_so}" "${PROJECT_SOURCE_DIR}/tools/make_test_apk.py"
    COMMENT "Building the APK with the guest tests"
    VERBATIM
)
add_custom_target(guest_tests_apk DEPENDS "${_guest_tests_apk}")

add_custom_target(guest_libs DEPENDS
    "${_guest_lib_header}"
    "${_guest_lib_missing_header}"
    "${_guest_test_apk_header}"
    "${_guest_test_apk_armeabi_header}")
add_dependencies(armbat_selftest guest_libs)
