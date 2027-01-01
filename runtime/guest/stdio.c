// Compatibility for bionic stdio statically linked into older applications.
//
// An application may carry its own copy of an older bionic stdio. That code
// reads and writes the 32-bit callbacks inside __sFILE itself (+0x24, +0x28,
// +0x2c) and keeps a cached 32-bit offset at +0x50, protected by __SOFF.
// Current libc still uses the same callback slots for fread/fwrite, but it
// keeps 64-bit seeking in the FILE extension and never maintains the legacy
// offset. An old fseeko therefore sees no 32-bit seek callback and fails with
// ESPIPE without issuing a syscall, while an old ftell can report a stale
// position after a refill. Old zip readers depend on both being correct.
//
// This library is mapped into the global symbol group before the application,
// so stream creation in libraries loaded later binds here. It calls libc's
// real stream functions and installs callbacks with the historical
// __sread/__swrite/__sseek semantics, including their exact offset-cache
// rules. The FILE extension and its 64-bit seek callback stay untouched.
//
// The stream wrappers only see streams created through the wrapped
// fopen/fdopen/freopen variants. Standard streams, tmpfile, popen, funopen and
// a statically linked fopen are outside their reach.

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

_Static_assert(sizeof(void*) == 4, "ARMv7 guest ABI required");
_Static_assert(sizeof(long) == 4, "32-bit long required");
_Static_assert(sizeof(off_t) == 4, "32-bit off_t required");

// Historical 32-bit bionic __sFILE layout, stable since the first NDK.
#define ARMBAT_FILE_FLAGS_OFFSET 0x0cu
#define ARMBAT_FILE_FD_OFFSET 0x0eu
#define ARMBAT_FILE_READ_OFFSET 0x24u
#define ARMBAT_FILE_SEEK_OFFSET 0x28u
#define ARMBAT_FILE_WRITE_OFFSET 0x2cu
#define ARMBAT_FILE_OFFSET_OFFSET 0x50u
#define ARMBAT_FILE_SAPP 0x0100u
#define ARMBAT_FILE_SOFF 0x1000u

typedef FILE* (*fopen_fn)(const char* path, const char* mode);
typedef FILE* (*fdopen_fn)(int fd, const char* mode);
typedef FILE* (*freopen_fn)(const char* path, const char* mode, FILE* stream);
typedef int (*vsnprintf_fn)(char* buffer, size_t size, const char* format, va_list args);

#define ARMBAT_FORMAT_STACK 256

static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static fopen_fn g_fopen;
static fdopen_fn g_fdopen;
static freopen_fn g_freopen;
static vsnprintf_fn g_vsnprintf;

static int FileDescriptor(void* cookie) {
    if (cookie == 0) {
        errno = EINVAL;
        return -1;
    }
    int16_t fd = -1;
    memcpy(&fd, (const unsigned char*)cookie + ARMBAT_FILE_FD_OFFSET, sizeof fd);
    if (fd < 0) {
        errno = EBADF;
    }
    return fd;
}

static uint16_t FileFlags(void* cookie) {
    uint16_t flags = 0;
    memcpy(&flags, (const unsigned char*)cookie + ARMBAT_FILE_FLAGS_OFFSET, sizeof flags);
    return flags;
}

static void SetFileFlags(void* cookie, uint16_t flags) {
    memcpy((unsigned char*)cookie + ARMBAT_FILE_FLAGS_OFFSET, &flags, sizeof flags);
}

static void SetCachedOffset(void* cookie, uint32_t offset) {
    memcpy((unsigned char*)cookie + ARMBAT_FILE_OFFSET_OFFSET, &offset, sizeof offset);
}

static void AdvanceCachedOffset(void* cookie, int bytes) {
    uint32_t offset = 0;
    memcpy(&offset, (const unsigned char*)cookie + ARMBAT_FILE_OFFSET_OFFSET, sizeof offset);
    offset += (uint32_t)bytes;
    SetCachedOffset(cookie, offset);
}

static void ClearCachedOffset(void* cookie) {
    SetFileFlags(cookie, (uint16_t)(FileFlags(cookie) & (uint16_t)~ARMBAT_FILE_SOFF));
}

// Historical __sread: a successful read advances the cached offset but does
// not make an unknown offset known; only a seek sets __SOFF. A failed read
// invalidates the cached offset.
static int LegacyRead(void* cookie, char* buffer, int count) {
    const int fd = FileDescriptor(cookie);
    if (fd < 0) {
        return -1;
    }
    ssize_t result;
    do {
        result = read(fd, buffer, (size_t)count);
    } while (result < 0 && errno == EINTR);
    if (result >= 0) {
        AdvanceCachedOffset(cookie, (int)result);
    } else {
        ClearCachedOffset(cookie);
    }
    return (int)result;
}

// Historical __swrite: append-mode streams seek to the end first, because a
// descriptor passed to fdopen need not carry O_APPEND. Writing always makes
// the cached offset unknown, and a successful write does not advance it.
static int LegacyWrite(void* cookie, const char* buffer, int count) {
    const int fd = FileDescriptor(cookie);
    if (fd < 0) {
        return -1;
    }
    if ((FileFlags(cookie) & ARMBAT_FILE_SAPP) != 0) {
        off_t ignored;
        do {
            ignored = lseek(fd, 0, SEEK_END);
        } while (ignored == (off_t)-1 && errno == EINTR);
    }
    ClearCachedOffset(cookie);
    ssize_t result;
    do {
        result = write(fd, buffer, (size_t)count);
    } while (result < 0 && errno == EINTR);
    return (int)result;
}

// Historical __sseek: lseek(2) with EINTR retry. Success installs the returned
// 32-bit position as the cached offset and marks it valid; failure clears the
// valid bit.
static fpos_t LegacySeek(void* cookie, fpos_t offset, int whence) {
    const int fd = FileDescriptor(cookie);
    if (fd < 0) {
        return (fpos_t)-1;
    }
    off_t result;
    do {
        result = lseek(fd, (off_t)offset, whence);
    } while (result == (off_t)-1 && errno == EINTR);
    if (result == (off_t)-1) {
        ClearCachedOffset(cookie);
        return (fpos_t)-1;
    }
    SetCachedOffset(cookie, (uint32_t)result);
    SetFileFlags(cookie, (uint16_t)(FileFlags(cookie) | ARMBAT_FILE_SOFF));
    return (fpos_t)result;
}

static void InstallLegacyCallbacks(FILE* file) {
    if (file == 0) {
        return;
    }
    int (*read_callback)(void*, char*, int) = LegacyRead;
    fpos_t (*seek_callback)(void*, fpos_t, int) = LegacySeek;
    int (*write_callback)(void*, const char*, int) = LegacyWrite;
    memcpy((unsigned char*)file + ARMBAT_FILE_READ_OFFSET, &read_callback,
           sizeof read_callback);
    memcpy((unsigned char*)file + ARMBAT_FILE_SEEK_OFFSET, &seek_callback,
           sizeof seek_callback);
    memcpy((unsigned char*)file + ARMBAT_FILE_WRITE_OFFSET, &write_callback,
           sizeof write_callback);
}

static void ResolveStreamFunctions(void) {
    // An explicit libc handle keeps dlsym on libc's own definition even though
    // this library interposes fopen in the global symbol group.
    void* libc = dlopen("libc.so", RTLD_LAZY);
    if (libc == 0) {
        return;
    }
    g_fopen = (fopen_fn)dlsym(libc, "fopen");
    g_fdopen = (fdopen_fn)dlsym(libc, "fdopen");
    g_freopen = (freopen_fn)dlsym(libc, "freopen");
    g_vsnprintf = (vsnprintf_fn)dlsym(libc, "vsnprintf");
}

static void EnsureStreamFunctions(void) {
    pthread_once(&g_once, ResolveStreamFunctions);
}

static FILE* WrapFopen(const char* path, const char* mode) {
    EnsureStreamFunctions();
    if (g_fopen == 0) {
        errno = ENOENT;
        return 0;
    }
    FILE* file = g_fopen(path, mode);
    InstallLegacyCallbacks(file);
    return file;
}

static FILE* WrapFdopen(int fd, const char* mode) {
    EnsureStreamFunctions();
    if (g_fdopen == 0) {
        errno = ENOENT;
        return 0;
    }
    FILE* file = g_fdopen(fd, mode);
    InstallLegacyCallbacks(file);
    return file;
}

static FILE* WrapFreopen(const char* path, const char* mode, FILE* stream) {
    EnsureStreamFunctions();
    if (g_freopen == 0) {
        errno = ENOENT;
        return 0;
    }
    FILE* file = g_freopen(path, mode, stream);
    InstallLegacyCallbacks(file);
    return file;
}

FILE* fopen(const char* path, const char* mode) { return WrapFopen(path, mode); }
FILE* fopen64(const char* path, const char* mode) { return WrapFopen(path, mode); }
FILE* fdopen(int fd, const char* mode) { return WrapFdopen(fd, mode); }
FILE* fdopen64(int fd, const char* mode) { return WrapFdopen(fd, mode); }
FILE* freopen(const char* path, const char* mode, FILE* stream) {
    return WrapFreopen(path, mode, stream);
}
FILE* freopen64(const char* path, const char* mode, FILE* stream) {
    return WrapFreopen(path, mode, stream);
}

static int FormatInto(char* destination, const char* format, va_list args) {
    EnsureStreamFunctions();
    if (g_vsnprintf == 0) {
        errno = ENOENT;
        return -1;
    }
    char stack[ARMBAT_FORMAT_STACK];
    va_list probe;
    va_copy(probe, args);
    const int length = g_vsnprintf(stack, sizeof stack, format, probe);
    va_end(probe);
    if (length < 0) {
        return length;
    }
    if ((size_t)length < sizeof stack) {
        memcpy(destination, stack, (size_t)length + 1);
        return length;
    }
    char* large = (char*)malloc((size_t)length + 1);
    if (large == 0) {
        errno = ENOMEM;
        return -1;
    }
    va_list write_args;
    va_copy(write_args, args);
    const int written = g_vsnprintf(large, (size_t)length + 1, format, write_args);
    va_end(write_args);
    if (written >= 0) {
        memcpy(destination, large, (size_t)written + 1);
    }
    free(large);
    return written;
}

static int RangesOverlap(const char* destination, size_t destination_size, const char* format,
                         size_t format_size) {
    if (destination_size == 0 || format_size == 0) {
        return 0;
    }
    const uintptr_t first = (uintptr_t)destination;
    const uintptr_t second = (uintptr_t)format;
    return first < second + format_size && second < first + destination_size;
}

static int FormatBounded(char* destination, size_t size, const char* format, va_list args) {
    EnsureStreamFunctions();
    if (g_vsnprintf == 0) {
        errno = ENOENT;
        return -1;
    }
    const size_t format_size = strlen(format) + 1;
    if (!RangesOverlap(destination, size, format, format_size)) {
        return g_vsnprintf(destination, size, format, args);
    }
    char stack[ARMBAT_FORMAT_STACK];
    char* copy = stack;
    if (format_size > sizeof stack) {
        copy = (char*)malloc(format_size);
        if (copy == 0) {
            errno = ENOMEM;
            return -1;
        }
    }
    memcpy(copy, format, format_size);
    const int result = g_vsnprintf(destination, size, copy, args);
    if (copy != stack) {
        free(copy);
    }
    return result;
}

// In-place formatting is undefined in C, but older applications depend on the
// format being read before the destination is written.
int vsprintf(char* destination, const char* format, va_list args) {
    return FormatInto(destination, format, args);
}

int sprintf(char* destination, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const int result = FormatInto(destination, format, args);
    va_end(args);
    return result;
}

int vsnprintf(char* destination, size_t size, const char* format, va_list args) {
    return FormatBounded(destination, size, format, args);
}

int snprintf(char* destination, size_t size, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const int result = FormatBounded(destination, size, format, args);
    va_end(args);
    return result;
}
