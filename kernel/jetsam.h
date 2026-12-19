// SPDX-License-Identifier: GPL-3.0-or-later

// Records of the guest's memorystatus state for a jetsam on the host (x86Sim's retail devices:
// its launcher reclaims idle daemons, extensions and background apps from them, with the same
// policy its simulator phones use). A phone's kernel keeps each process in a priority band
// (launchd's spawn attributes, RunningBoard's memorystatus_control), tracks the dirty state of
// the daemons launchd lets exit when clean (proc_track_dirty / proc_set_dirty), and kills the
// idle band first when memory runs short. Here the host does the killing, so the state goes out
// as files in IDROID_JETSAM_DIR (unset: none, and the calls do what they did before):
//   jetsam/<host pid>     one line, padded to 64 bytes: "<band> <dirty flags> <user data>
//                         <darwin bg> <darwin role> <memory limit MB>"; dirty flags 1 tracked,
//                         2 allows idle exit, 4 dirty; -1: never set. (The format of x86Sim's
//                         Darling records, plus the limit.)
//   suspended/<host pid>  exists while RunningBoard has it suspended (pid_suspend); mtime: since
//   exe/<host pid>        the guest path of its executable
// A host pid is the process's pid in the device's PID namespace. The directory is the host's to
// clear at each boot; a record older than its process is an earlier process's.
#pragma once

#include <cstdint>

namespace idroid::jetsam {

// The records' directory, or nullptr when there are none.
const char* dir();
inline bool on() { return dir() != nullptr; }

struct Record {
  int32_t priority = -1;
  uint32_t dirty = 0;
  uint64_t user_data = 0;
  int32_t bg = -1;
  int32_t role = -1;
  int32_t limit_mb = -1;
};

// proc_info DIRTYCONTROL's dirty flags, as proc_get_dirty reports them.
inline constexpr uint32_t kTracked = 0x1, kAllowsIdleExit = 0x2, kIsDirty = 0x4;

void write(int32_t host_pid, const Record& r);
void exe(int32_t host_pid, const char* guest_path);
void suspended(int32_t host_pid, bool suspended);

}  // namespace idroid::jetsam
