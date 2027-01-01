// API 24 libart-compiler exports the OAT header version string used by
// protectors probing the runtime. Each Java_test_* answers PASSED or a line.

#include <dlfcn.h>
#include <stdlib.h>

#define PASSED 0x600d  // guest_tests.cpp
#define CHECK(condition) \
    if (!(condition)) return __LINE__

int Java_test_art_compiler_oat_version(void) {
    void* handle = dlopen("libart-compiler.so", RTLD_NOW);
    CHECK(handle != NULL);
    const char* version =
        (const char*)dlsym(handle, "_ZN3art9OatHeader11kOatVersionE");
    CHECK(version != NULL);
    CHECK(atoi(version) == 79);
    dlclose(handle);
    return PASSED;
}
