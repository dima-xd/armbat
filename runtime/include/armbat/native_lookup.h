#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace armbat {

// The address ART binds a native method's name to, among the libraries the
// Java side loaded (`loaded`, handle by path): the first library in path order
// whose dlsym finds the name, never the one loaded last. ART's list is a map
// keyed by path (JavaVMExt's Libraries::FindNativeMethodInternal), and dlsym
// on a handle also searches the library's dependencies. 0 when none finds it.
template <typename Dlsym>
std::uint32_t ResolveLoadedNative(const std::map<std::string, std::uint32_t>& loaded,
                                  const std::string& name, Dlsym&& dlsym) {
    for (const auto& [path, handle] : loaded) {
        if (const std::uint32_t address = dlsym(handle, name); address != 0) {
            return address;
        }
    }
    return 0;
}

}  // namespace armbat
