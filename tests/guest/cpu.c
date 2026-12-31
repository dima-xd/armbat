// The hardware limit used to size a worker pool must survive a thread rename.
#include <stdio.h>
#include <sys/prctl.h>

#define PASSED 0x600d  // guest_tests.cpp

static unsigned MaxFrequency(void) {
    FILE* file = fopen("/sys/devices/system/cpu/cpu0/cpufreq/cpuinfo_max_freq", "r");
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
