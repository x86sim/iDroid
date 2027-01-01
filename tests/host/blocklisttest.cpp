// SPDX-License-Identifier: GPL-3.0-or-later

// The list of blocks a new device's first image is made from (kernel/block_list.h): what is written is read again, by
// address and once each; a list of another cache, a cut or a damaged one gives nothing, and no count in it is believed.
//   scripts/test-host.sh
#include <cstdio>
#include <random>

#include "../../kernel/block_list.h"

static int failed = 0;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); failed = 1; } } while (0)

int main() {
  using namespace idroid::block_list;
  const uint8_t uuid[16] = {1, 2, 3}, other[16] = {1, 2, 4};
  const uint64_t flag = uint64_t{1} << 56;
  const std::vector<uint64_t> blocks = {0x180004000, flag | 0x180004000, 0x180000000, 0x1ffffff00, 0x180004000, flag | 0x19a2b3c4c};
  const std::vector<uint64_t> sorted = {0x180000000, 0x180004000, flag | 0x180004000, flag | 0x19a2b3c4c, 0x1ffffff00};
  const std::string list = encode(blocks, uuid);
  CHECK(decode(list, uuid) == sorted);
  CHECK(decode(list, other).empty());
  CHECK(decode("", uuid).empty() && decode("not a list of blocks at all", uuid).empty());
  CHECK(decode(encode({}, uuid), uuid).empty());

  // cut anywhere, it is refused or ends at a group's end
  for (size_t n = 0; n < list.size(); ++n) {
    const auto got = decode(list.substr(0, n), uuid);
    CHECK(got.size() < sorted.size());
  }
  // a count far beyond the file, and one that overflows
  std::string bad = list.substr(0, 25);
  put(bad, 40'000'000);
  CHECK(decode(bad, uuid).empty());
  bad = list.substr(0, 25);
  put(bad, ~uint64_t{0});
  CHECK(decode(bad, uuid).empty());

  std::mt19937_64 rng(1);
  std::vector<uint64_t> many;
  for (int i = 0; i < 200000; ++i) many.push_back(0x180000000 + (rng() % 0x80000000 & ~uint64_t{3}));
  const std::string big = encode(many, uuid);
  std::sort(many.begin(), many.end());
  many.erase(std::unique(many.begin(), many.end()), many.end());
  CHECK(decode(big, uuid) == many);
  for (int i = 0; i < 2000; ++i) {  // damaged: whatever comes out, nothing is read past the end (run with -fsanitize=address)
    std::string d = big.substr(0, 4000);
    for (int k = 0; k < 4; ++k) d[24 + rng() % (d.size() - 24)] = static_cast<char>(rng());
    decode(d, uuid);
  }
  puts(failed ? "blocklisttest: FAILED" : "blocklisttest: ok");
  return failed;
}
