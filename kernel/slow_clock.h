// SPDX-License-Identifier: GPL-3.0-or-later

// The phone's clock at another speed (--clock-file). Its time is the host's minus a lag that grows while it is slow, the
// same for mach time and the date, so that the clocks never step and agree with each other. All of ikernel runs on it: the
// linker turns ikernel's clock reads and timed waits here (--wrap in CMakeLists.txt), so a deadline of the guest's, its
// timers, the display's beat and the times ikernel puts into events belong together without a change where they are used.
// The GPU, the network and what the host does stay on real time.
//
// The file has two copies of a pair of stretches of constant speed; `cur` names the good one. A writer sets the second
// stretch's start a few ms ahead: all processes change speed at the same moment. x86Sim writes it (`x86sim clock`).
#pragma once

#include <ctime>

namespace idroid::slow_clock {

// Maps the file, before anything reads a clock that the guest sees. False (errno): the clock is the host's.
bool open(const char* path);

// Whether there is one: the phone's clock may change its speed at any moment, also during a wait.
inline bool g_in_use = false;

// How long a wait of the phone's `*ts` that starts now is on the host, in `*out`; `ts` itself on real time or without one.
const timespec* span(const timespec* ts, timespec* out);

}  // namespace idroid::slow_clock
