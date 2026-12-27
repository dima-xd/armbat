#pragma once

#include <cstddef>
#include <cstdint>

namespace armbat {

// Keeps a raw driver GL error until the guest's own glGetError asks for it.
void QueueHostGlError(unsigned int error);

namespace frame {

// True when the opt-in frame diagnostics property is enabled for this run.
bool HleTraceEnabled();

// Logs and preserves an error produced by one graphics HLE call.
void ObserveGraphicsCall(const char* name, const std::uint32_t* args, std::size_t count,
                         std::uint32_t result);

// Logs one opt-in diagnostic snapshot at a frame boundary; no-op unless enabled.
void ProbeFrame(const char* boundary);

// Returns an EGL error saved before a diagnostic probe, or 0 when none is held.
unsigned int TakeEglError();

}  // namespace frame
}  // namespace armbat
