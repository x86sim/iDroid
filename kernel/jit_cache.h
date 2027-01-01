// SPDX-License-Identifier: GPL-3.0-or-later

// Saved translations of the shared cache's code (kernel/jit.cpp; x86-64 hosts only): --jit-cache DIR.
//
// Experimental: a whole trainer image loaded in launchd makes every process start with it, which costs memory
// as processes write to its pages (block links); see x86sim's docs/RETAIL.md for the measurements.
//
// The first process (launchd's) loads DIR/<cache UUID>-<key>.bin once the shared cache is mapped, before any guest
// code runs, so every process it forks starts with those translations (fork keeps them). The trainer process
// (SpringBoard, which runs most of the frameworks' code by the time the Home Screen settles) saves its translations
// of the shared cache's range there 45 s after it starts and again 2 min later. The key is the dyld cache's UUID, this
// ikernel binary and the host CPU's features. A rebuilt ikernel or another processor makes its image from the blocks of the
// one used last; files nothing used for a day or two go.
#pragma once
#include <cstdint>

namespace idroid::jit {
#if defined(__aarch64__) || defined(__arm64__)
inline void set_cache_dir(const char*) {}
inline void set_block_list(const char*) {}
inline int write_block_list(const char*, const char*) { return 1; }
inline void cache_mapped(uint64_t, uint64_t, uint64_t, uint64_t) {}
inline void quiet_cache_notes(bool) {}
inline void cache_code_changed(uint64_t, uint64_t) {}
inline void drop_old_program() {}
struct DyldTextMapping {
  DyldTextMapping(uint64_t, uint64_t) {}
};
#else
// While one lives, a mapping at [at, at + size) is dyld's text, the same in every process (loader::kept_dyld_text). Where
// that is loader::kDyldAt the image has its code, and drops none of it.
struct DyldTextMapping {
  DyldTextMapping(uint64_t at, uint64_t size);
  ~DyldTextMapping();
};
// An exec, before the new program's first instruction: what the old one translated goes. Dropped later as
// a changed mapping, every block was unlinked first, which wrote to each of its pages: every process launchd
// started had 1 MB of launchd's and xpcproxy's dead code of its own.
void drop_old_program();
// While on, mappings within the shared cache's range drop no translations (a remap of the same cache at exec, whose
// words that differ are named after it with cache_code_changed).
void quiet_cache_notes(bool on);
// The shared cache's code at [addr, addr + len) changed: its translations go.
void cache_code_changed(uint64_t addr, uint64_t len);
void set_cache_dir(const char* dir);
// The list of blocks a new device's first image is made from (block_list.h), and ikernel --jit-list, which writes one.
void set_block_list(const char* path);
int write_block_list(const char* image, const char* out);
// The shared cache is mapped at [base, base + size) and dyld at `dyld`: the first process loads the saved translations
void cache_mapped(uint64_t base, uint64_t size, uint64_t dyld, uint64_t dyld_entry);
#endif
}  // namespace idroid::jit
