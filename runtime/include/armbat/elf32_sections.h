#pragma once

#include <vector>

namespace armbat {

// Adds a minimal section table when the API 24 linker cannot read the
// image's dynamic table through the section headers it has.
bool RepairElf32SectionHeaders(std::vector<unsigned char>* image);

}  // namespace armbat
