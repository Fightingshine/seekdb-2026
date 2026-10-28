/* Copyright (c) 2025 OceanBase. Licensed under the Apache License, Version 2.0. */
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <limits>
#include <random>
#include <string>
#include <vector>

// Compile this isolated test with -fno-access-control. The iterator is final,
// so subclass-based access is unavailable. Including the implementation tests
// the actual template bodies without exporting a product-only test interface.
// The production source and its comparator are never copied into this test.
#include "storage/retrieval/ob_text_daat_iter.cpp"

using namespace oceanbase;
using namespace oceanbase::common;
using namespace oceanbase::storage;

namespace
{
constexpr uint64_t SEED = 0x5345454b44423134ULL;
constexpr int64_t RANDOM_PAIRS_PER_TYPE = 200000;
uint64_t comparisons = 0;
uint64_t null_comparisons = 0;
uint64_t fallback_comparisons = 0;

int sign(const int value)
{
  return value < 0 ? -1 : (value > 0 ? 1 : 0);
}

template <bool UINT64_ID>
void check_pair(ObTextDaaTIter &iter, ObDatumCmpFuncType oracle,
                const ObDatum &left, const ObDatum &right,
                const bool malformed_binary = false)
{
  int expected = 777;
  int actual = 888;
  const int expected_ret = oracle(left, right, expected, nullptr);
  const int actual_ret = iter.compare_docids<UINT64_ID>(left, right, actual);
  ++comparisons;
  null_comparisons += left.is_null() || right.is_null();
  fallback_comparisons += malformed_binary;
  if (expected_ret != actual_ret
      || (OB_SUCCESS == expected_ret && sign(expected) != sign(actual))) {
    std::fprintf(stderr,
        "FAIL pair=%llu type=%s left_null=%d right_null=%d left_len=%u right_len=%u "
        "expected_ret=%d actual_ret=%d expected_cmp=%d actual_cmp=%d\n",
        static_cast<unsigned long long>(comparisons), UINT64_ID ? "uint64" : "binary",
        static_cast<int>(left.is_null()), static_cast<int>(right.is_null()),
        static_cast<unsigned>(left.len_), static_cast<unsigned>(right.len_),
        expected_ret, actual_ret, expected, actual);
    std::abort();
  }
}

template <bool UINT64_ID>
void check_both_orders(ObTextDaaTIter &iter, ObDatumCmpFuncType oracle,
                       const ObDatum &left, const ObDatum &right,
                       const bool malformed_binary = false)
{
  check_pair<UINT64_ID>(iter, oracle, left, right, malformed_binary);
  check_pair<UINT64_ID>(iter, oracle, right, left, malformed_binary);
}

ObDatum uint_datum(const uint64_t &value, const bool is_null = false)
{
  return ObDatum(reinterpret_cast<const char *>(&value), sizeof(value), is_null);
}

ObDatum binary_datum(const std::string &value)
{
  return ObDatum(value.data(), static_cast<uint32_t>(value.size()), false);
}

void check_uint64(ObTextDaaTIter &iter, std::mt19937_64 &rng)
{
  const auto *funcs = ObDatumFuncs::get_basic_func(ObUInt64Type, CS_TYPE_BINARY);
  if (nullptr == funcs || nullptr == funcs->null_first_cmp_) { std::abort(); }
  const ObDatumCmpFuncType oracle = funcs->null_first_cmp_;
  iter.id_cmp_ = oracle;
  const std::array<uint64_t, 15> edges = {{
      0, 1, 2, 127, 128, 255, 256, 65535, 65536,
      (1ULL << 32) - 1, 1ULL << 32,
      (1ULL << 63) - 1, 1ULL << 63,
      std::numeric_limits<uint64_t>::max() - 1,
      std::numeric_limits<uint64_t>::max()}};
  const ObDatum null_datum(nullptr, 0, true);
  for (const uint64_t &left : edges) {
    check_both_orders<true>(iter, oracle, uint_datum(left), null_datum);
    for (const uint64_t &right : edges) {
      check_both_orders<true>(iter, oracle, uint_datum(left), uint_datum(right));
    }
  }
  check_pair<true>(iter, oracle, null_datum, null_datum);
  for (int64_t i = 0; i < RANDOM_PAIRS_PER_TYPE; ++i) {
    const uint64_t left_value = rng();
    uint64_t right_value = rng();
    switch (i % 5) {
      case 0: right_value = left_value; break;
      case 1: right_value = left_value + 1; break; // unsigned wrap is intentional
      case 2: right_value = left_value ^ (1ULL << 63); break;
      default: break;
    }
    const bool left_null = 0 == (rng() & 31);
    const bool right_null = 0 == (rng() & 31);
    check_both_orders<true>(iter, oracle,
        uint_datum(left_value, left_null), uint_datum(right_value, right_null));
  }
}

void check_binary(ObTextDaaTIter &iter, std::mt19937_64 &rng)
{
  const auto *funcs = ObDatumFuncs::get_basic_func(ObVarcharType, CS_TYPE_BINARY);
  if (nullptr == funcs || nullptr == funcs->null_first_cmp_) { std::abort(); }
  const ObDatumCmpFuncType oracle = funcs->null_first_cmp_;
  iter.id_cmp_ = oracle;
  const ObDatum null_datum(nullptr, 0, true);
  const ObDatum null_pointer_empty(nullptr, 0, false);
  std::vector<std::string> edges;
  const std::array<size_t, 15> lengths = {{0, 1, 2, 3, 4, 7, 8, 9, 15, 16, 17, 31, 32, 39, 40}};
  for (const size_t length : lengths) {
    for (const unsigned char byte : {0U, 1U, 32U, 65U, 127U, 128U, 255U}) {
      edges.emplace_back(length, static_cast<char>(byte));
    }
    std::string ascending(length, '\0');
    std::string descending(length, '\0');
    for (size_t j = 0; j < length; ++j) {
      ascending[j] = static_cast<char>(j * 7);
      descending[j] = static_cast<char>(255 - j * 5);
    }
    edges.push_back(ascending);
    edges.push_back(descending);
  }
  // Common prefixes, embedded NULs, trailing spaces, and byte order that is
  // different from little-endian integer order all need the exact collation.
  edges.emplace_back("prefix");
  edges.emplace_back("prefix ");
  edges.emplace_back("prefix  ");
  edges.emplace_back("prefix\0", 7);
  edges.emplace_back("prefix\0x", 8);
  edges.emplace_back("\x00\xff", 2);
  edges.emplace_back("\x01\x00", 2);
  edges.emplace_back("\xff\x00", 2);
  for (const auto &left : edges) {
    const ObDatum l = binary_datum(left);
    check_both_orders<false>(iter, oracle, l, null_datum);
    check_both_orders<false>(iter, oracle, l, null_pointer_empty);
    for (const auto &right : edges) {
      check_both_orders<false>(iter, oracle, l, binary_datum(right));
    }
  }
  check_pair<false>(iter, oracle, null_datum, null_datum);
  check_pair<false>(iter, oracle, null_pointer_empty, null_pointer_empty);
  for (int64_t i = 0; i < RANDOM_PAIRS_PER_TYPE; ++i) {
    // Offsetting storage exercises unaligned binary pointers without integer
    // loads. Both buffers outlive the two comparator calls.
    std::array<char, 48> left_bytes;
    std::array<char, 48> right_bytes;
    for (size_t j = 0; j < left_bytes.size(); ++j) {
      left_bytes[j] = static_cast<char>(rng());
      right_bytes[j] = static_cast<char>(rng());
    }
    const size_t left_offset = rng() % 8;
    const size_t right_offset = rng() % 8;
    const uint32_t left_len = rng() % 41;
    uint32_t right_len = rng() % 41;
    if (i % 4 != 3) {
      // Equality, shared prefixes with unequal lengths, and a changed last
      // byte prevent random data from testing only the first-byte decision.
      if (i % 4 != 1) { right_len = left_len; }
      const size_t shared_len = std::min(left_len, right_len);
      std::copy_n(left_bytes.data() + left_offset, shared_len,
                  right_bytes.data() + right_offset);
      if (i % 4 == 2 && shared_len > 0) {
        right_bytes[right_offset + shared_len - 1] ^= static_cast<char>(0x80);
      }
    }
    const bool left_null = 0 == (rng() & 31);
    const bool right_null = 0 == (rng() & 31);
    const ObDatum left(left_bytes.data() + left_offset, left_len, left_null);
    const ObDatum right(right_bytes.data() + right_offset, right_len, right_null);
    check_both_orders<false>(iter, oracle, left, right);
  }

  // The original comparator logs invalid positive-length/null-pointer input
  // and returns its existing result. The new path must delegate it unchanged.
  const ObDatum malformed(nullptr, 1, false);
  const char byte = 'x';
  const ObDatum valid(&byte, 1, false);
  check_both_orders<false>(iter, oracle, malformed, valid, true);
  check_pair<false>(iter, oracle, malformed, malformed, true);
}
} // namespace

int main()
{
  std::mt19937_64 rng(SEED);
  ObTextDaaTIter iter;
  check_uint64(iter, rng);
  check_binary(iter, rng);
  if (comparisons < 100000) { std::abort(); }
  std::printf("{\"status\":\"PASS\",\"seed\":%llu,\"comparisons\":%llu,"
              "\"random_pairs_per_type\":%lld,\"null_comparisons\":%llu,"
              "\"malformed_binary_comparisons\":%llu}\n",
      static_cast<unsigned long long>(SEED), static_cast<unsigned long long>(comparisons),
      static_cast<long long>(RANDOM_PAIRS_PER_TYPE),
      static_cast<unsigned long long>(null_comparisons),
      static_cast<unsigned long long>(fallback_comparisons));
  return 0;
}
