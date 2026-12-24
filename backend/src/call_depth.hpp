// The call-depth limit (spec/native.md §4), shared by the direct emitter and
// the MLIR lowering so that both decide alike.
//
// Every function receives its own depth (the entry's is 1) and passes one more
// to the functions it calls. It has to compare that with the limit only if the
// limit can be reached there.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace pegasus::native {

// The reference interpreter's `Limits::max_depth`.
constexpr std::uint64_t kMaxDepth = 100000;

// Which functions must check their depth. calls[f] lists every function that f
// may call, directly or through a function value (repetitions allowed);
// function `entry` is called once, at depth 1.
//
// Functions are taken in topological order: one whose callers have all been
// taken is called at a depth of at most one more than the deepest of them.
// Functions on a cycle, and all functions called from one, are never taken;
// their depth has no static bound.
inline std::vector<bool> must_check_depth(const std::vector<std::vector<std::size_t>> &calls, std::size_t entry,
                                          std::uint64_t limit = kMaxDepth) {
  std::vector<std::size_t> callers(calls.size(), 0), ready;
  std::vector<std::uint64_t> deepest(calls.size(), 1);
  std::vector<bool> check(calls.size(), true);
  for (auto &callees : calls)
    for (std::size_t g : callees) ++callers[g];
  if (callers[entry] == 0) ready.push_back(entry);
  while (!ready.empty()) {
    std::size_t f = ready.back();
    ready.pop_back();
    check[f] = deepest[f] > limit;
    for (std::size_t g : calls[f]) {
      if (deepest[g] < deepest[f] + 1) deepest[g] = deepest[f] + 1;
      if (--callers[g] == 0) ready.push_back(g);
    }
  }
  return check;
}

}  // namespace pegasus::native
