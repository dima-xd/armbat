#pragma once

#include <string>
#include <string_view>
#include <utility>

namespace armbat {

// The host roots a guest's shared-storage paths map onto.
struct SharedStorageMap {
    std::string shared_root;
    std::string external_root;
    std::string obb_root;
    std::string package;
};

// Maps a shared-storage path, keeping app-private trees inside their own roots.
inline std::string MapSharedStoragePath(const std::string& path, const SharedStorageMap& map) {
    if (map.shared_root.empty()) {
        return path;
    }
    if (path == map.shared_root ||
        (path.size() > map.shared_root.size() &&
         path.compare(0, map.shared_root.size(), map.shared_root) == 0 &&
         path[map.shared_root.size()] == '/')) {
        return path;
    }
    for (const std::string_view shared :
         {"/sdcard", "/mnt/sdcard", "/storage/emulated/0", "/storage/self/primary",
          "/storage/sdcard0", "/storage/sdcard"}) {
        if (path.compare(0, shared.size(), shared) != 0) {
            continue;
        }
        if (path.size() == shared.size()) {
            return map.shared_root;
        }
        if (path[shared.size()] != '/') {
            continue;
        }
        const std::string rest = path.substr(shared.size() + 1);
        if (!map.package.empty()) {
            for (const auto& [prefix, root] :
                 {std::pair{"Android/data/" + map.package, map.external_root},
                  std::pair{"Android/obb/" + map.package, map.obb_root}}) {
                if (root.empty() || rest.compare(0, prefix.size(), prefix) != 0) {
                    continue;
                }
                if (rest.size() == prefix.size() || rest[prefix.size()] == '/') {
                    return root + rest.substr(prefix.size());
                }
            }
        }
        return map.shared_root + "/" + rest;
    }
    return path;
}

}  // namespace armbat
