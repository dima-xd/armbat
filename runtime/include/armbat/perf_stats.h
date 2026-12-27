#pragma once

#include <cstdint>

namespace armbat::perf {

void Configure(bool enabled);
void RecordFrame();
int Snapshot(int64_t* out, int capacity);

}  // namespace armbat::perf
