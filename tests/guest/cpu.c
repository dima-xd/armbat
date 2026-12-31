// The hardware limit used to size a worker pool must survive a thread rename.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define PASSED 0x600d  // guest_tests.cpp
#define CPU0 "/sys/devices/system/cpu/cpu0"
#define MAX_FREQ "cpuinfo_max_freq"

static unsigned MaxFrequency(void) {
    FILE* file = fopen(CPU0 "/cpufreq/" MAX_FREQ, "r");
    if (file == NULL) {
        return 0;
    }
    unsigned khz = 0;
    const int read = fscanf(file, "%u", &khz);
    fclose(file);
    return read == 1 ? khz : 0;
}

int Java_test_cpu_1max_1frequency_1survives_1rename(void) {
    const unsigned before = MaxFrequency();
    if (before == 0) {
        return PASSED;  // CPUFreq is optional.
    }
    char saved[16];
    if (prctl(PR_GET_NAME, saved, 0, 0, 0) != 0 ||
        prctl(PR_SET_NAME, "UnityMain", 0, 0, 0) != 0) {
        return __LINE__;
    }
    const unsigned after = MaxFrequency();
    if (prctl(PR_SET_NAME, saved, 0, 0, 0) != 0) {
        return __LINE__;
    }
    return before == after ? PASSED : __LINE__;
}

// Check file identity so the test also catches a host read on kernels where
// the host and the snapshot happen to report the same frequency.
static int SameFileAt(const char* directory, const char* name, const struct stat* expected) {
    const int dir = open(directory, O_PATH | O_DIRECTORY);
    if (dir < 0) {
        return 0;
    }
    const int fd = openat(dir, name, O_RDONLY);
    struct stat opened, lookup;
    const int same = fd >= 0 && fstat(fd, &opened) == 0 &&
                     opened.st_dev == expected->st_dev && opened.st_ino == expected->st_ino &&
                     fstatat(dir, name, &lookup, 0) == 0 &&
                     lookup.st_dev == expected->st_dev && lookup.st_ino == expected->st_ino;
    if (fd >= 0) {
        close(fd);
    }
    close(dir);
    return same;
}

int Java_test_cpu_1max_1frequency_1openat(void) {
    if (MaxFrequency() == 0) {
        return PASSED;  // CPUFreq may be absent or unreadable.
    }
    struct stat absolute;
    if (stat(CPU0 "/cpufreq/" MAX_FREQ, &absolute) != 0) {
        return __LINE__;
    }
    if (!SameFileAt(CPU0 "/cpufreq", MAX_FREQ, &absolute)) {
        return __LINE__;
    }
    if (!SameFileAt(CPU0, "cpufreq/" MAX_FREQ, &absolute)) {
        return __LINE__;
    }
    // Matching the basename alone would make this succeed.
    const int fd = openat(-1, MAX_FREQ, O_RDONLY);
    if (fd >= 0) {
        close(fd);
        return __LINE__;
    }
    return errno == EBADF ? PASSED : __LINE__;
}
