// SPDX-License-Identifier: GPL-3.0-or-later

// The translator backend's pieces (kernel/jit.cpp, kernel/jit_fp16.cpp).
#pragma once
#include <dynarmic/interface/A64/a64.h>

#include <cstdint>

#include "arch.h"

namespace idroid::jit {

// What the software instructions (jit_fp16.cpp) see of a guest thread.
struct GuestThread {
  Dynarmic::A64::Jit* jit;
  uint64_t GetCNTPCT() const { return arch::cntvct(); }
};

// Executes one instruction dynarmic leaves to its interpreter on the thread's state: FEAT_FP16
// vector arithmetic, FJCVTZS, FRINTTS. False if it is not one of them (nothing changed).
bool fp16_interpret(GuestThread& t, uint32_t insn);

}  // namespace idroid::jit
