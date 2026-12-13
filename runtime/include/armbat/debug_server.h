#pragma once

namespace armbat {

class GuestArena;
class GuestKernel;

// The channel a debugging agent drives from a PC, over `adb forward`.
//
// It is a line protocol on 127.0.0.1: one command per line in, one JSON object
// per line out. Observe commands answer from state that already exists; the
// control commands (stop, step, breakpoints, watchpoints) go through one debug
// core, so a stopped thread is always stopped in the same place by the same
// rules.
//
// Enabled with `adb shell setprop debug.armbat.port 7717` before the world
// starts. With the property unset the whole cost is one property read, so it can
// stay in the build.
void StartDebugServerIfEnabled(GuestArena* arena, GuestKernel* kernel);

}  // namespace armbat
