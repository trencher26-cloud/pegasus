// Optimizations on the lowered module (LLVM dialect) that LLVM -O2 does not
// do itself (spec/mlir.md §6). They never change what a program does: which
// trap fires, and when, included.
#include "pegasus/mlir/Lowering.h"

#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/IRMapping.h"
#include "mlir/IR/Matchers.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Transforms/Passes.h"

using namespace mlir;

namespace pegasus::pg {
namespace {

// The most operations worth computing ahead (measured: bench/README.md,
// PIR0.6j). More of them cost what the mispredicted branches did.
constexpr unsigned kMaxCost = 6;

bool isCheck(Operation &op) {
  auto c = dyn_cast<LLVM::CallOp>(op);
  return c && c.getCallee() && c.getCallee()->starts_with("pg.check");
}

// Can `op` run although its arm is not taken? It must not trap or write, and
// its result must be defined whatever its operands are, also where the arm has a
// check to rule some out: the conditions of all checks are computed before any
// is tested. `cost` grows by the work it does.
bool speculatable(Operation &op, unsigned &cost) {
  if (isa<LLVM::ConstantOp, LLVM::ZeroOp, LLVM::AddressOfOp, LLVM::ExtractValueOp>(op)) return true;
  if (auto load = dyn_cast<LLVM::LoadOp>(op)) {
    ++cost;
    return !load.getVolatile_() && load.getAddr().getDefiningOp<LLVM::AllocaOp>();
  }
  if (isa<LLVM::UDivOp, LLVM::URemOp, LLVM::SDivOp, LLVM::SRemOp>(op)) {
    // Only by a positive power of two: a shift or a mask, and a correction for
    // negative operands.
    bool sg = isa<LLVM::SDivOp, LLVM::SRemOp>(op);
    cost += sg ? 2 : 1;
    APInt d;
    return matchPattern(op.getOperand(1), m_ConstantInt(&d)) && d.isPowerOf2() && !(sg && d.isNegative());
  }
  if (isa<LLVM::ShlOp, LLVM::LShrOp, LLVM::AShrOp>(op)) {
    // Shifting by the width or more is undefined.
    ++cost;
    APInt n;
    return matchPattern(op.getOperand(1), m_ConstantInt(&n)) && n.ult(n.getBitWidth());
  }
  // Negating a condition costs nothing: it becomes part of a test.
  if (isa<LLVM::XOrOp>(op) && op.getResult(0).getType().isInteger(1)) return true;
  if (isa<LLVM::AddOp, LLVM::SubOp, LLVM::MulOp, LLVM::AndOp, LLVM::OrOp, LLVM::XOrOp, LLVM::ICmpOp, LLVM::SelectOp, LLVM::ZExtOp, LLVM::SExtOp, LLVM::TruncOp,
          LLVM::SAddWithOverflowOp, LLVM::UAddWithOverflowOp, LLVM::SSubWithOverflowOp, LLVM::USubWithOverflowOp,
          LLVM::SMulWithOverflowOp, LLVM::UMulWithOverflowOp, LLVM::SAddSat, LLVM::UAddSat, LLVM::SSubSat,
          LLVM::USubSat>(op)) {
    ++cost;
    return true;
  }
  return false;
}

// `v` = `x` op constant (or constant op `x`): returns `x`.
Value ofConstant(Value v) {
  if (auto e = v.getDefiningOp<LLVM::ExtractValueOp>()) v = e.getContainer();
  Operation *d = v.getDefiningOp();
  if (!d) return {};
  if (isa<LLVM::ZExtOp, LLVM::SExtOp, LLVM::TruncOp>(d)) return d->getOperand(0);
  if (!isa<LLVM::AddOp, LLVM::SubOp, LLVM::MulOp, LLVM::AndOp, LLVM::OrOp, LLVM::XOrOp, LLVM::ShlOp, LLVM::LShrOp,
           LLVM::AShrOp, LLVM::UDivOp, LLVM::URemOp, LLVM::SDivOp, LLVM::SRemOp, LLVM::SAddWithOverflowOp,
           LLVM::UAddWithOverflowOp, LLVM::SSubWithOverflowOp, LLVM::USubWithOverflowOp, LLVM::SMulWithOverflowOp,
           LLVM::UMulWithOverflowOp>(d))
    return {};
  if (matchPattern(d->getOperand(1), m_Constant())) return d->getOperand(0);
  if (matchPattern(d->getOperand(0), m_Constant())) return d->getOperand(1);
  return {};
}

// Is `v` worked out from constants and a loop counter (a value that changes by
// a constant from one iteration to the next)?
bool counter(Value v) {
  while (Value x = ofConstant(v)) v = x;
  auto arg = dyn_cast<BlockArgument>(v);
  if (!arg) return matchPattern(v, m_Constant());
  Block *blk = arg.getOwner();
  for (auto it = blk->pred_begin(), e = blk->pred_end(); it != e; ++it) {
    auto br = dyn_cast<BranchOpInterface>((*it)->getTerminator());
    if (!br) continue;
    Value in = br.getSuccessorOperands(it.getSuccessorIndex())[arg.getArgNumber()];
    if (!in) continue;
    if (auto x = in.getDefiningOp<LLVM::ExtractValueOp>()) in = x.getContainer();
    Operation *d = in.getDefiningOp();
    if (d && isa<LLVM::AddOp, LLVM::SubOp, LLVM::SAddWithOverflowOp, LLVM::UAddWithOverflowOp,
                 LLVM::SSubWithOverflowOp, LLVM::USubWithOverflowOp>(d) &&
        ofConstant(in) == v)
      return true;
  }
  return false;
}

// Does `c` test a single bit of data, like `n % 2 == 0`? Such a bit is close
// to a coin toss, so the processor mispredicts the branch every other time or
// so. Nothing else says that of a condition: comparisons and rare cases are
// usually predicted well, and then the branch is cheaper than both arms
// (bench/README.md, PIR0.6j). The bit of a counter follows a pattern the
// processor learns, so `x`, the value tested, must not be one.
bool testsBit(Value c, Value &x) {
  auto cmp = c.getDefiningOp<LLVM::ICmpOp>();
  APInt with;  // what the bit is compared with
  if (!cmp || (cmp.getPredicate() != LLVM::ICmpPredicate::eq && cmp.getPredicate() != LLVM::ICmpPredicate::ne) ||
      !matchPattern(cmp.getRhs(), m_ConstantInt(&with)))
    return false;
  Operation *d = cmp.getLhs().getDefiningOp();
  APInt n;
  if (!d || d->getNumOperands() != 2) return false;
  x = d->getOperand(0);
  if (!matchPattern(d->getOperand(1), m_ConstantInt(&n))) {
    if (!isa<LLVM::AndOp>(d) || !matchPattern(x, m_ConstantInt(&n))) return false;
    x = d->getOperand(1);
  }
  // A result the operation cannot have (`x % 2 == 7`) makes `c` a constant.
  if (isa<LLVM::AndOp>(d)) return n.isPowerOf2() && (with.isZero() || with == n);
  if (n != 2) return false;
  return (isa<LLVM::URemOp>(d) && with.ule(1)) || (isa<LLVM::SRemOp>(d) && (with.ule(1) || with.isAllOnes()));
}

// One side of a branch: a block of its own that goes on to `merge`, or the
// edge to `merge` itself.
struct Arm {
  Block *block = nullptr;
  ValueRange args;     // passed to `block`
  Block *merge;
  ValueRange results;  // passed to `merge`
};

bool arm(Block *from, Block *dest, ValueRange args, Arm &a) {
  if (dest->getSinglePredecessor() != from) return false;
  auto br = dyn_cast<LLVM::BrOp>(dest->getTerminator());
  if (!br) return false;
  a = {dest, args, br.getDest(), br.getDestOperands()};
  return true;
}

// if c { A } else { B }, where the arms only compute and check, becomes
//
//   compute A and B
//   if every check of both passes { select } else { if c { A } else { B } }
//
// for an unpredictable `c`. The first branch goes one way nearly always;
// a failed check runs the original code, so it traps exactly as before, or not
// at all if it belongs to the other arm. LLVM leaves such a diamond alone,
// because a check is a branch to a call.
bool speculate(LLVM::CondBrOp br) {
  Block *from = br->getBlock(), *t = br.getTrueDest(), *f = br.getFalseDest();
  Value tested;
  if (t == f || !testsBit(br.getCondition(), tested) || counter(tested)) return false;
  Arm a, b;
  bool ta = arm(from, t, br.getTrueDestOperands(), a), fa = arm(from, f, br.getFalseDestOperands(), b);
  if (ta && fa) {
    if (a.merge != b.merge) return false;
  } else if (ta && a.merge == f) {
    b = {nullptr, {}, f, br.getFalseDestOperands()};
  } else if (fa && b.merge == t) {
    a = {nullptr, {}, t, br.getTrueDestOperands()};
  } else {
    return false;
  }
  if (a.merge == a.block || a.merge == b.block) return false;

  unsigned cost = 0, checks = 0;
  for (Block *blk : {a.block, b.block}) {
    if (!blk) continue;
    for (Operation &op : blk->without_terminator()) {
      if (isCheck(op)) {
        if (!matchPattern(op.getOperand(0), m_One())) ++checks;
      } else if (!speculatable(op, cost)) {
        return false;
      }
    }
  }
  for (auto [x, y] : llvm::zip(a.results, b.results))
    if (x != y) ++cost;
  // Without a check LLVM decides better by itself.
  if (checks == 0 || cost > kMaxCost) return false;

  Location l = br.getLoc();
  OpBuilder bld(br);
  IRMapping map;
  Value ok;
  for (Arm *x : {&a, &b}) {
    if (!x->block) continue;
    map.map(x->block->getArguments(), x->args);
    for (Operation &op : x->block->without_terminator()) {
      if (!isCheck(op)) {
        bld.clone(op, map);
        continue;
      }
      if (matchPattern(op.getOperand(0), m_One())) continue;
      Value c = map.lookupOrDefault(op.getOperand(0));
      ok = ok ? bld.create<LLVM::AndOp>(l, ok, c).getResult() : c;
    }
  }
  Region *region = from->getParent();
  Block *fast = bld.createBlock(region, std::next(from->getIterator()));
  Block *slow = bld.createBlock(region, std::next(fast->getIterator()));
  bld.setInsertionPointToEnd(fast);
  SmallVector<Value> results;
  for (auto [x, y] : llvm::zip(a.results, b.results)) {
    Value vx = map.lookupOrDefault(x), vy = map.lookupOrDefault(y);
    results.push_back(vx == vy ? vx : bld.create<LLVM::SelectOp>(l, br.getCondition(), vx, vy).getResult());
  }
  bld.create<LLVM::BrOp>(l, results, a.merge);
  bld.setInsertionPoint(br);
  bld.create<LLVM::CondBrOp>(l, ok, fast, ValueRange{}, slow, ValueRange{}, std::pair<uint32_t, uint32_t>(2000, 1));
  br->moveBefore(slow, slow->end());
  return true;
}

struct SpeculateChecks : PassWrapper<SpeculateChecks, OperationPass<LLVM::LLVMFuncOp>> {
  MLIR_DEFINE_EXPLICIT_INTERNAL_INLINE_TYPE_ID(SpeculateChecks)
  StringRef getArgument() const override { return "pg-speculate-checks"; }
  void runOnOperation() override {
    SmallVector<LLVM::CondBrOp> brs;
    auto find = [&] {
      brs.clear();
      getOperation().walk([&](LLVM::CondBrOp br) {
        Value x;
        if (testsBit(br.getCondition(), x)) brs.push_back(br);
      });
      return !brs.empty();
    };
    if (!find()) return;  // leave the function exactly as it is
    // Variables become values, so that `if c { x += y }` is an arm that only
    // computes, and a counter can be told from data.
    OpPassManager values(LLVM::LLVMFuncOp::getOperationName());
    values.addPass(createMem2Reg());
    if (failed(runPipeline(values, getOperation()))) return signalPassFailure();
    if (!find()) return;
    for (LLVM::CondBrOp br : brs) (void)speculate(br);
  }
};

}  // namespace

bool optimize(ModuleOp mod) {
  PassManager pm(mod.getContext());
  pm.addNestedPass<LLVM::LLVMFuncOp>(std::make_unique<SpeculateChecks>());
  return succeeded(pm.run(mod));
}

}  // namespace pegasus::pg
