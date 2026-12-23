// Large values (spec/native.md §3), shared by the direct emitter and the MLIR
// lowering so that both decide alike.
//
// LLVM handles a first-class aggregate element by element, at a cost that
// grows faster than linearly. A value with more than kLargeLeaves scalars
// therefore lives in memory: its operand is a pointer to storage that is
// written once, where the value is defined, and only read afterwards.
#pragma once

#include <cstdint>
#include <cstdlib>

namespace pegasus::native {

// Chosen by measurement: bench/README.md.
constexpr std::uint64_t kLargeLeaves = 16;

// PEGASUS_LARGE_LEAVES overrides the threshold. It changes speed, never
// meaning, and lets the tests force every aggregate through memory (0).
inline std::uint64_t large_leaves() {
  static const std::uint64_t n = [] {
    const char *e = std::getenv("PEGASUS_LARGE_LEAVES");
    return e && *e ? std::strtoull(e, nullptr, 10) : kLargeLeaves;
  }();
  return n;
}

// a + b * n without overflow; "too many" is all that matters.
constexpr std::uint64_t leaves_add(std::uint64_t a, std::uint64_t b, std::uint64_t n = 1) {
  constexpr std::uint64_t cap = 1ull << 32;
  if (a >= cap || b >= cap || (b != 0 && n >= cap / b)) return cap;
  return a + b * n >= cap ? cap : a + b * n;
}

}  // namespace pegasus::native
