// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <atomic>
#include <cstdint>

// x86sim profile (prof.cpp).
namespace idroid::prof {
// A thread's guest registers as last known: in translated code, those at its last block that stored them.
struct Registers {
  uint64_t pc = 0, lr = 0, fp = 0;
  bool in_guest = false;  // in translated code, not in the kernel for it
};

// A request file for this process: takes it. The debugger's request signal brings it here.
bool check_request(const char* dir, const char* udid);
void reset_after_fork();

// jit.cpp: of a gdbstub::ThreadState's cpu, which stays while the threads' list is held.
bool read_registers(void* cpu, Registers* out);
uint64_t block_at(void* cpu, uint64_t host_ip);
}  // namespace idroid::prof
