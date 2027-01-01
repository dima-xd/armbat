// Formatting into a destination that overlaps the format string, as old
// protectors and applications expect. Each Java_test_* answers PASSED, or the
// line of the check that failed.

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/uio.h>
#include <unistd.h>

#define PASSED 0x600d  // guest_tests.cpp
#define CHECK(condition) \
    if (!(condition)) return __LINE__

static int CallVsprintf(char* destination, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const int result = vsprintf(destination, format, args);
    va_end(args);
    return result;
}

static int CallVsnprintf(char* destination, size_t size, const char* format, ...) {
    va_list args;
    va_start(args, format);
    const int result = vsnprintf(destination, size, format, args);
    va_end(args);
    return result;
}

// A five-digit pid overwrites the unconsumed tail of its own format string.
int Java_test_sprintf_in_place_path(void) {
    char buffer[64] = "/proc/%d/cmdline";
    const int length = sprintf(buffer, buffer, 12345);
    CHECK(strcmp(buffer, "/proc/12345/cmdline") == 0);
    CHECK(length == (int)strlen(buffer));
    return PASSED;
}

int Java_test_vsprintf_overlapping_format(void) {
    char buffer[64] = "%s/%d";
    const int length = CallVsprintf(buffer, buffer, "proc", 9876);
    CHECK(strcmp(buffer, "proc/9876") == 0);
    CHECK(length == (int)strlen(buffer));

    memset(buffer, 0, sizeof buffer);
    strcpy(buffer, "xx%d yyy");
    char* destination = buffer + 2;
    const int shifted = sprintf(destination, buffer, 77);
    CHECK(strcmp(destination, "xx77 yyy") == 0);
    CHECK(shifted == 8);
    return PASSED;
}

int Java_test_snprintf_truncates_overlapping_format(void) {
    char buffer[16] = "%s-%d-long-tail";
    const int length = snprintf(buffer, sizeof buffer, buffer, "abcdef", 123);
    CHECK(strcmp(buffer, "abcdef-123-long") == 0);
    CHECK(length == 20);

    char zero[16] = "%d tail";
    const int counted = snprintf(zero, 0, zero, 7);
    CHECK(counted == 6);
    CHECK(strcmp(zero, "%d tail") == 0);
    return PASSED;
}

int Java_test_vsnprintf_overlapping_format(void) {
    char buffer[32] = "value=%06d tail";
    const int length = CallVsnprintf(buffer, sizeof buffer, buffer, 42);
    CHECK(strcmp(buffer, "value=000042 tail") == 0);
    CHECK(length == (int)strlen(buffer));
    return PASSED;
}

int Java_test_formatting_long_output_overlap(void) {
    char buffer[512];
    memset(buffer, 'A', 300);
    strcpy(buffer + 300, "%d");
    const int length = sprintf(buffer, buffer, 7);
    CHECK(length == 301);
    CHECK(strlen(buffer) == 301);
    CHECK(buffer[299] == 'A' && buffer[300] == '7' && buffer[301] == '\0');

    memset(buffer, 'B', 300);
    strcpy(buffer + 300, "%d");
    const int bounded = snprintf(buffer, sizeof buffer, buffer, 9);
    CHECK(bounded == 301);
    CHECK(strlen(buffer) == 301);
    CHECK(buffer[299] == 'B' && buffer[300] == '9' && buffer[301] == '\0');
    return PASSED;
}

int Java_test_sprintf_without_overlap(void) {
    char buffer[64];
    const int length = sprintf(buffer, "%s:%d", "plain", 15);
    CHECK(strcmp(buffer, "plain:15") == 0);
    CHECK(length == 8);

    const int bounded = snprintf(buffer, sizeof buffer, "%s:%d", "plain", 16);
    CHECK(strcmp(buffer, "plain:16") == 0);
    CHECK(bounded == 8);
    return PASSED;
}

int Java_test_writev_skips_zero_length_iovec(void) {
    int fds[2];
    CHECK(pipe(fds) == 0);
    static const char payload[] = "zero-length iovec";
    const size_t size = sizeof(payload) - 1;
    const struct iovec vectors[2] = {{NULL, 0}, {(void*)payload, size}};
    const ssize_t written = writev(fds[1], vectors, 2);
    close(fds[1]);
    char buffer[32] = {0};
    const ssize_t got = read(fds[0], buffer, sizeof(buffer));
    close(fds[0]);
    CHECK(written == (ssize_t)size);
    CHECK(got == written);
    CHECK(memcmp(buffer, payload, size) == 0);
    return PASSED;
}
