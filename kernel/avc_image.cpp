// SPDX-License-Identifier: GPL-3.0-or-later

// avc.cpp as an image of guest code: the translator backend (jit.cpp) maps it into the guest, which cannot call
// this program's own functions. Built freestanding for arm64 and linked at a fixed address (avc_image.ld).
#include "avc.cpp"

namespace idroid::avc {
[[gnu::section(".entries"), gnu::used]] extern const Entries kEntries = {create, register_ios_hevc,
                                                                         mac_create_session, mac_hardware_query, &active};
}  // namespace idroid::avc

// What the compiler calls for struct copies and rows of pixels.
extern "C" {
[[gnu::used, clang::no_builtin]] void* memcpy(void* to, const void* from, size_t n) {
  auto d = static_cast<char*>(to);
  auto s = static_cast<const char*>(from);
  for (; n >= 16; n -= 16, d += 16, s += 16) {
    __uint128_t v;
    __builtin_memcpy(&v, s, 16);
    __builtin_memcpy(d, &v, 16);
  }
  while (n--) *d++ = *s++;
  return to;
}
[[gnu::used, clang::no_builtin]] void* memset(void* to, int c, size_t n) {
  auto d = static_cast<char*>(to);
  while (n--) *d++ = static_cast<char>(c);
  return to;
}
}
