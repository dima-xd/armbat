# The binaries below are cross-compiled for the device and run over adb (see
# README), so they are deliberately not registered with ctest: a host-side
# `ctest` could only ever report "exec format error".
add_executable(armbat-selftest runtime/selftest_cli.cpp)
target_link_libraries(armbat-selftest PRIVATE armbat_selftest armbat_warnings)
target_compile_features(armbat-selftest PRIVATE cxx_std_20)

# Repeatable microbenchmarks for the host/guest boundary, run over adb.
add_executable(armbat-bench runtime/bench_cli.cpp)
target_link_libraries(armbat-bench PRIVATE armbat_core armbat_warnings)
target_compile_features(armbat-bench PRIVATE cxx_std_20)
add_dependencies(armbat-bench guest_blob)

# Headless container: `armbat-apk <application.apk>` maps the APK's ARMv7
# libraries and prints what happened. Same class the shell uses.
add_executable(armbat-apk apk_tool.cpp)
target_link_libraries(armbat-apk PRIVATE armbat_core armbat_warnings)
target_compile_features(armbat-apk PRIVATE cxx_std_20)

# The read window the kernel serves read-only descriptors from: its own file, so
# the position bookkeeping can be checked against read()/lseek() without a guest.
add_executable(read_window_test read_window_test.cpp ../runtime/src/kernel/read_window.cpp)
target_include_directories(read_window_test PRIVATE ../runtime/include)
target_compile_features(read_window_test PRIVATE cxx_std_20)

# Shared-storage aliases and the app-private Android/data and Android/obb roots,
# without a guest container.
add_executable(shared_storage_path_test shared_storage_path_test.cpp)
target_include_directories(shared_storage_path_test PRIVATE ../runtime/include)
target_compile_features(shared_storage_path_test PRIVATE cxx_std_20)

# Which library a Java_* name binds to when two loaded libraries export it, in
# either load order: the lookup rule GuestContainer follows, without a guest.
add_executable(native_lookup_test native_lookup_test.cpp)
target_include_directories(native_lookup_test PRIVATE ../runtime/include)
target_compile_features(native_lookup_test PRIVATE cxx_std_20)

# The section table the API 24 linker needs in front of an unpacked image whose
# own section headers were stripped or zeroed, without a guest container.
add_executable(elf_sections_test elf_sections_test.cpp
    ../runtime/src/loader/elf32_sections.cpp)
target_include_directories(elf_sections_test PRIVATE ../runtime/include)
target_compile_features(elf_sections_test PRIVATE cxx_std_20)

# The uniform precision match that glLinkProgram runs, against the device's own
# GLES driver in a pbuffer context: whether a refused pair links, and whether the
# shaders, which other programs can share, keep the guest's source.
add_executable(gles_precision_test gles_precision_test.cpp)
target_link_libraries(gles_precision_test PRIVATE armbat_core armbat_warnings EGL GLESv2)
target_compile_features(gles_precision_test PRIVATE cxx_std_20)

# Which buffer and which arrays a guest's draw reads, against the device's own
# GLES driver: with vertex array objects, two contexts and arrays left enabled. Also
# the OES calls whose working name depends on the context.
add_executable(gles_binding_test gles_binding_test.cpp)
target_link_libraries(gles_binding_test PRIVATE armbat_core armbat_warnings EGL GLESv3)
target_compile_features(gles_binding_test PRIVATE cxx_std_20)

# The output effect of an application that presents from Java, after its context
# is replaced, against the device's own GLES driver.
add_executable(image_context_test image_context_test.cpp)
target_link_libraries(image_context_test PRIVATE armbat_core armbat_warnings EGL GLESv2)
target_compile_features(image_context_test PRIVATE cxx_std_20)

# The S3TC decoder against texels worked out by hand, and what a guest reads back
# from the textures it uploads, against the device's own GLES driver.
add_executable(s3tc_test s3tc_test.cpp)
target_link_libraries(s3tc_test PRIVATE armbat_core armbat_warnings EGL GLESv3)
target_compile_features(s3tc_test PRIVATE cxx_std_20)

# Closing an HLE registry waits for an active handler and refuses new calls.
add_executable(dispatch_close_test dispatch_close_test.cpp)
target_link_libraries(dispatch_close_test PRIVATE armbat_core armbat_warnings)
target_compile_features(dispatch_close_test PRIVATE cxx_std_20)

# Recursive read leases stay safe when a writer is waiting on the arena.
add_executable(arena_lock_test arena_lock_test.cpp)
target_link_libraries(arena_lock_test PRIVATE armbat_core armbat_warnings)
target_compile_features(arena_lock_test PRIVATE cxx_std_20)

# How many references a guest deleted inside one native call the JNI bridge
# keeps alive until the call returns: bounded, oldest released first, each once.
add_executable(deferred_releases_test deferred_releases_test.cpp)
target_include_directories(deferred_releases_test PRIVATE ../runtime/include)
target_compile_features(deferred_releases_test PRIVATE cxx_std_20)

# Guest memory dex scanning: header validation, checksum, dedup and page perms.
add_executable(guest_dex_test guest_dex_test.cpp)
target_link_libraries(guest_dex_test PRIVATE armbat_core armbat_warnings)
target_compile_features(guest_dex_test PRIVATE cxx_std_20)

# The C tests of guest/, inside a container: `armbat-guest-tests <apk>` with the
# guest-tests.apk that the build leaves in guest/.
add_executable(armbat-guest-tests guest_tests.cpp)
target_link_libraries(armbat-guest-tests PRIVATE armbat_core armbat_warnings)
target_compile_features(armbat-guest-tests PRIVATE cxx_std_20)
add_dependencies(armbat-guest-tests guest_tests_apk)
