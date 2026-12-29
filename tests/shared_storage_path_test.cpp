// Checks the shared-storage path aliases the guest container maps, including
// the Android/data and Android/obb roots and alias boundaries.
#include <stdio.h>

#include <string>

#include "armbat/guest_paths.h"

namespace {

int failures = 0;

const std::string kShared = "/host/shared/armbat";
const std::string kExternal = kShared + "/android/data/com.example.game";
const std::string kObb = kShared + "/android/obb/com.example.game";
const armbat::SharedStorageMap kMap{kShared, kExternal, kObb, "com.example.game"};

void Check(const std::string& what, const std::string& got, const std::string& expected) {
    if (got == expected) {
        printf("  ok   %s\n", what.c_str());
        return;
    }
    printf("  FAIL %s: got \"%s\", expected \"%s\"\n", what.c_str(), got.c_str(),
           expected.c_str());
    ++failures;
}

std::string Mapped(const std::string& path) {
    return armbat::MapSharedStoragePath(path, kMap);
}

void ExpectMapped(const std::string& path, const std::string& expected) {
    Check(path + " -> " + expected, Mapped(path), expected);
}

void ExpectUnchanged(const std::string& path) {
    Check(path + " unchanged", Mapped(path), path);
}

}  // namespace

int main() {
    const char* const aliases[] = {
        "/sdcard",
        "/mnt/sdcard",
        "/storage/emulated/0",
        "/storage/self/primary",
        "/storage/sdcard0",
        "/storage/sdcard",
    };

    printf("shared storage aliases\n");
    for (const char* alias : aliases) {
        const std::string root = alias;
        ExpectMapped(root, kShared);
        ExpectMapped(root + "/", kShared + "/");
        ExpectMapped(root + "/gameloft/gameloft2zero",
                     kShared + "/gameloft/gameloft2zero");
        ExpectMapped(root + "/Android/data/com.example.game", kExternal);
        ExpectMapped(root + "/Android/data/com.example.game/files/save.bin",
                     kExternal + "/files/save.bin");
        ExpectMapped(root + "/Android/obb/com.example.game", kObb);
        ExpectMapped(root + "/Android/obb/com.example.game/main.obb",
                     kObb + "/main.obb");
        ExpectMapped(root + "/Android/data/com.example.game2/file",
                     kShared + "/Android/data/com.example.game2/file");
        ExpectMapped(root + "/Android/obb/com.example.game2/file",
                     kShared + "/Android/obb/com.example.game2/file");
        ExpectMapped(root + "/Android/data/com.other/file",
                     kShared + "/Android/data/com.other/file");
        ExpectUnchanged(root + "2/gameloft");
        ExpectUnchanged(root + "x");
    }

    printf("paths already in the shared root or unrelated\n");
    ExpectUnchanged(kShared);
    ExpectUnchanged(kShared + "/gameloft/gameloft2zero");
    ExpectUnchanged(kShared + "2/gameloft");
    ExpectUnchanged("/data/local/tmp/file");
    ExpectUnchanged("gameloft/gameloft2zero");
    ExpectUnchanged("");

    printf("empty configuration\n");
    {
        const armbat::SharedStorageMap no_shared{"", kExternal, kObb, "com.example.game"};
        Check("/sdcard/gameloft unchanged without a shared root",
              armbat::MapSharedStoragePath("/sdcard/gameloft", no_shared), "/sdcard/gameloft");
        Check("/mnt/sdcard/Android/data/com.example.game unchanged without a shared root",
              armbat::MapSharedStoragePath("/mnt/sdcard/Android/data/com.example.game", no_shared),
              "/mnt/sdcard/Android/data/com.example.game");

        const armbat::SharedStorageMap no_package{kShared, kExternal, kObb, ""};
        Check("/sdcard/Android/data/com.example.game falls back to shared without a package",
              armbat::MapSharedStoragePath("/sdcard/Android/data/com.example.game", no_package),
              kShared + "/Android/data/com.example.game");

        const armbat::SharedStorageMap no_roots{kShared, "", "", "com.example.game"};
        Check("Android/data falls back to shared without an external root",
              armbat::MapSharedStoragePath("/sdcard/Android/data/com.example.game/file", no_roots),
              kShared + "/Android/data/com.example.game/file");
        Check("Android/obb falls back to shared without an obb root",
              armbat::MapSharedStoragePath("/sdcard/Android/obb/com.example.game/main.obb",
                                           no_roots),
              kShared + "/Android/obb/com.example.game/main.obb");
    }

    printf("%s (%d failures)\n", failures == 0 ? "PASS" : "FAIL", failures);
    return failures == 0 ? 0 : 1;
}
