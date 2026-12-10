#pragma once

#include <cstdint>
#include <map>
#include <string>

namespace armbat {

// The file name System.loadLibrary maps a library name to ("foo" is
// "libfoo.so"). A native caller may hand over the file name itself.
inline std::string LibraryFile(const std::string& name) {
    std::string file = name;
    if (file.compare(0, 3, "lib") != 0) {
        file = "lib" + file;
    }
    if (file.size() < 3 || file.compare(file.size() - 3, 3, ".so") != 0) {
        file += ".so";
    }
    return file;
}

// Whether a load names the image at `path`, whose file name is `file`.
// System.load gives a path, which names that one file: an archive's libfoo.so
// and a libfoo.so unpacked elsewhere are two libraries. System.loadLibrary
// gives a name, which never holds a separator (ART refuses one), answered by
// the file it maps to or by the image's soname.
inline bool NamesLibrary(const std::string& library, const std::string& path,
                         const std::string& file, const std::string& soname) {
    if (library.find('/') != std::string::npos) {
        return library == path;
    }
    const std::string wanted = LibraryFile(library);
    return file == wanted || soname == wanted || soname == library;
}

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
