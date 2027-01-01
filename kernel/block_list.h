// SPDX-License-Identifier: GPL-3.0-or-later

// A list of translated blocks as a file of its own: where the shared cache's code was run, for a new device's first
// image (jit.cpp, migrate_image). Positions only, none of the code. 8 bytes "IDBLKS01", the cache's UUID, then for each
// value of the descriptors' top byte: that byte, the number of blocks (a varint), and for each block, by address, how
// many instructions it lies after the one before (a varint).
#pragma once
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>
#include <vector>

namespace idroid::block_list {

inline constexpr char kMagic[9] = "IDBLKS01";
inline constexpr uint64_t kPc = (uint64_t{1} << 56) - 1;

inline void put(std::string& out, uint64_t v) {
  for (; v >= 0x80; v >>= 7) out.push_back(static_cast<char>(v | 0x80));
  out.push_back(static_cast<char>(v));
}

inline std::string encode(const std::vector<uint64_t>& blocks, const uint8_t uuid[16]) {
  std::map<uint8_t, std::vector<uint64_t>> by;
  for (uint64_t d : blocks) by[static_cast<uint8_t>(d >> 56)].push_back(d & kPc);
  std::string out(kMagic, 8);
  out.append(reinterpret_cast<const char*>(uuid), 16);
  for (auto& [top, at] : by) {
    std::sort(at.begin(), at.end());
    at.erase(std::unique(at.begin(), at.end()), at.end());
    out.push_back(static_cast<char>(top));
    put(out, at.size());
    uint64_t last = 0;
    for (uint64_t pc : at) put(out, (pc - last) >> 2), last = pc;
  }
  return out;
}

// By address, as a new image has them. Nothing where the file is not such a list, is cut short, or is of another cache.
inline std::vector<uint64_t> decode(const std::string& in, const uint8_t uuid[16]) {
  constexpr size_t kMost = 50'000'000;
  if (in.size() < 24 || memcmp(in.data(), kMagic, 8) != 0 || memcmp(in.data() + 8, uuid, 16) != 0) return {};
  std::vector<uint64_t> out;
  size_t at = 24;
  bool ok = true;
  auto get = [&] {
    uint64_t v = 0;
    for (int shift = 0; shift < 63; shift += 7) {
      if (at >= in.size()) break;
      const uint8_t b = static_cast<uint8_t>(in[at++]);
      v |= static_cast<uint64_t>(b & 0x7f) << shift;
      if (!(b & 0x80)) return v;
    }
    ok = false;
    return uint64_t{0};
  };
  while (ok && at < in.size()) {
    const uint64_t top = static_cast<uint64_t>(static_cast<uint8_t>(in[at++])) << 56;
    const uint64_t n = get();
    if (!ok || n > kMost - out.size()) return {};
    uint64_t pc = 0;
    for (uint64_t i = 0; ok && i < n; ++i) {
      pc += get() << 2;
      if (pc > kPc) ok = false;
      out.push_back(top | pc);
    }
  }
  if (!ok) return {};
  std::sort(out.begin(), out.end(), [](uint64_t a, uint64_t b) { return (a & kPc) != (b & kPc) ? (a & kPc) < (b & kPc) : a < b; });
  return out;
}

inline std::string read_file(const char* path) {
  std::string s;
  if (FILE* f = fopen(path, "rbe")) {
    char b[65536];
    size_t n;
    while ((n = fread(b, 1, sizeof b, f)) > 0) s.append(b, n);
    fclose(f);
  }
  return s;
}

}  // namespace idroid::block_list
