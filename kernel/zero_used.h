// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstring>

namespace idroid {

// Makes the elements of a static table zero again, whose zero bytes mean unused, writing only to those that are not. For
// the tables a fork's child starts over: written from end to end, they were 110 KB of its own in every process, and
// hardly any had been used.
template <class T, size_t N>
void zero_used(T (&table)[N]) {
  static constexpr char kZero[sizeof(T)] = {};
  for (T& e : table)
    if (memcmp(&e, kZero, sizeof e) != 0) memset(static_cast<void*>(&e), 0, sizeof e);
}

}  // namespace idroid
