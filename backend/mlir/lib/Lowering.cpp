// pg -> LLVM dialect (spec/mlir.md §5). A dialect conversion that reproduces
// backend/src/emit_llvm.cpp: same native subset (refused with the same
// messages), same integer semantics, traps, runtime calls, call-depth limit
// and result printing (spec/native.md §2-§4).
//
// Structure:
//  1. Reachability from the entry (only what the entry needs is lowered,
//     exactly as the direct emitter); unreachable functions are erased.
//  2. Support check: everything outside the native subset is refused before
//     any rewriting, so the conversion patterns never meet it.
//  3. Module-level declarations and helpers: the runtime, the
//     check helpers, 128-bit division, `**`, and array fill loops.
//  4. applyFullConversion with one pattern per pg operation plus func.func.
//     Every pattern is a straight-line rewrite: run-time checks call small
//     internal `alwaysinline` helpers (`pg.check*`) that branch to the
//     runtime's noreturn trap, so no pattern edits the CFG; LLVM inlines them
//     back into exactly the direct emitter's check-and-branch.
//  5. The C entry point: `pg.program` calls the entry and prints its result;
//     `main` runs it on the runtime's large-stack thread.
//
// No exception is thrown through MLIR code: the analysis walks blocks with
// header-only iterators, and the patterns report failure instead.
#include "pegasus/mlir/Lowering.h"

#include "pegasus/mlir/PegasusDialect.h"

#include "../../src/call_depth.hpp"
#include "../../src/large.hpp"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/Dialect/LLVMIR/LLVMTypes.h"
#include "mlir/Dialect/LLVMIR/Transforms/LegalizeForExport.h"
#include "mlir/IR/Builders.h"
#include "mlir/IR/PatternMatch.h"
#include "mlir/IR/SymbolTable.h"
#include "mlir/Transforms/RegionUtils.h"
#include "mlir/Target/LLVMIR/Dialect/Builtin/BuiltinToLLVMIRTranslation.h"
#include "mlir/Target/LLVMIR/Dialect/LLVMIR/LLVMToLLVMIRTranslation.h"
#include "mlir/Target/LLVMIR/Export.h"
#include "mlir/Transforms/DialectConversion.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include <map>
#include <set>
#include <stdexcept>
#include <vector>

namespace pegasus::pg {
using namespace mlir;

void registerLoweringDialects(MLIRContext &ctx) { ctx.getOrLoadDialect<LLVM::LLVMDialect>(); }

namespace {

struct Unsupported : std::runtime_error {
  using std::runtime_error::runtime_error;
};
struct Inconsistent : std::runtime_error {
  using std::runtime_error::runtime_error;
};

// `!pg.float` kinds (pir::FloatTy).
constexpr unsigned kF32 = 2, kF64 = 3;

struct StructDef {
  std::string name;
  std::vector<std::string> fieldNames;
  std::vector<Type> fieldTypes;
};

struct VariantDef {
  std::string name;
  std::vector<Type> fields;  // enum payload, or captured values
  std::string callee;        // function values: the function called (a symbol)
};
// A sum: an enum, or a defunctionalized function type (spec/native.md §3) with
// one variant per function closed over by a `pg.closure` of that type.
struct EnumDef {
  std::string name;
  std::vector<VariantDef> variants;
};

//===----------------------------------------------------------------------===//
// Module information
//===----------------------------------------------------------------------===//

struct Info {
  std::vector<StructDef> structs;
  std::vector<EnumDef> enums;
  std::map<const void *, EnumDef> fns;  // by function type; name = `fn<k>`

  explicit Info(ModuleOp mod) {
    if (auto arr = mod->getAttrOfType<ArrayAttr>("pg.structs"))
      for (Attribute a : arr) {
        auto d = dyn_cast<DictionaryAttr>(a);
        auto name = d ? d.getAs<StringAttr>("name") : StringAttr();
        auto names = d ? d.getAs<ArrayAttr>("field_names") : ArrayAttr();
        auto tys = d ? d.getAs<ArrayAttr>("field_types") : ArrayAttr();
        if (!name || !names || !tys || names.size() != tys.size()) throw Inconsistent("malformed pg.structs");
        StructDef s;
        s.name = name.str();
        for (Attribute n : names) {
          auto sn = dyn_cast<StringAttr>(n);
          if (!sn) throw Inconsistent("malformed pg.structs");
          s.fieldNames.push_back(sn.str());
        }
        for (Attribute t : tys) {
          auto ta = dyn_cast<TypeAttr>(t);
          if (!ta) throw Inconsistent("malformed pg.structs");
          s.fieldTypes.push_back(ta.getValue());
        }
        structs.push_back(std::move(s));
      }
    if (auto arr = mod->getAttrOfType<ArrayAttr>("pg.enums"))
      for (Attribute a : arr) {
        auto d = dyn_cast<DictionaryAttr>(a);
        auto name = d ? d.getAs<StringAttr>("name") : StringAttr();
        auto names = d ? d.getAs<ArrayAttr>("variant_names") : ArrayAttr();
        auto tys = d ? d.getAs<ArrayAttr>("variant_types") : ArrayAttr();
        if (!name || !names || !tys || names.size() != tys.size()) throw Inconsistent("malformed pg.enums");
        EnumDef e;
        e.name = name.str();
        for (auto [n, fs] : llvm::zip(names, tys)) {
          auto sn = dyn_cast<StringAttr>(n);
          auto fa = dyn_cast<ArrayAttr>(fs);
          if (!sn || !fa) throw Inconsistent("malformed pg.enums");
          VariantDef v{sn.str(), {}};
          for (Attribute t : fa) {
            auto ta = dyn_cast<TypeAttr>(t);
            if (!ta) throw Inconsistent("malformed pg.enums");
            v.fields.push_back(ta.getValue());
          }
          e.variants.push_back(std::move(v));
        }
        enums.push_back(std::move(e));
      }
  }

  const StructDef &structDef(unsigned id) const {
    if (id >= structs.size()) throw Inconsistent("struct id out of range");
    return structs[id];
  }
  const EnumDef &enumDef(unsigned id) const {
    if (id >= enums.size()) throw Inconsistent("enum id out of range");
    return enums[id];
  }
  static bool isSum(Type t) { return isa<EnumType, FnType>(t); }
  const EnumDef *findSum(Type t) const {
    if (auto et = dyn_cast<EnumType>(t)) return et.getId() < enums.size() ? &enums[et.getId()] : nullptr;
    auto it = fns.find(t.getAsOpaquePointer());
    return it == fns.end() ? nullptr : &it->second;
  }
  const EnumDef &sum(Type t) const {
    if (const EnumDef *d = findSum(t)) return *d;
    throw Inconsistent("a sum type without a definition");
  }
  // For helper names: `enum3`, `fn0`.
  std::string sumName(Type t) const {
    if (auto et = dyn_cast<EnumType>(t)) return "enum" + std::to_string(et.getId());
    return sum(t).name;
  }
  EnumDef &fnSum(Type t) {
    auto [it, fresh] = fns.try_emplace(t.getAsOpaquePointer());
    if (fresh) it->second.name = "fn" + std::to_string(fns.size() - 1);
    return it->second;
  }
  // The `pg.closure` operations of the reachable functions, by type.
  void collectFunctions(ModuleOp mod, ArrayRef<func::FuncOp> order) {
    for (func::FuncOp f : order)
      for (Block &b : f.getBody())
        for (Operation &op : b) {
          auto c = dyn_cast<ClosureOp>(op);
          if (!c) continue;
          auto g = mod.lookupSymbol<func::FuncOp>(c.getCallee());
          auto t = cast<FnType>(c.getType());
          if (!g || g.getFunctionType().getNumInputs() != c.getCaptures().size() + t.getParams().size())
            throw Inconsistent("closure type");
          EnumDef &d = fnSum(t);
          std::string callee = c.getCallee().str();
          if (llvm::any_of(d.variants, [&](const VariantDef &v) { return v.callee == callee; })) continue;
          auto name = g->getAttrOfType<StringAttr>("pg.name");
          VariantDef v{name ? name.str() : callee, {}, callee};
          for (Type p : g.getFunctionType().getInputs().take_front(c.getCaptures().size())) v.fields.push_back(p);
          d.variants.push_back(std::move(v));
        }
  }
  // Large values (large.hpp): kept in memory, their operands are pointers.
  uint64_t leaves(Type t) const {
    using native::leaves_add;
    uint64_t n = 0;
    if (isa<StrType>(t)) return 2;
    if (auto at = dyn_cast<ArrayType>(t)) return leaves_add(0, leaves(at.getElem()), at.getLen());
    if (isa<TupleType, StructType>(t)) {
      for (Type e : fields(t)) n = leaves_add(n, leaves(e));
      return n;
    }
    if (isSum(t)) {
      n = 1;
      for (const VariantDef &v : sum(t).variants)
        for (Type e : v.fields) n = leaves_add(n, leaves(e));
      return n;
    }
    return 1;
  }
  bool large(Type t) const {
    if (!isa<TupleType, StructType, ArrayType, EnumType, FnType>(t)) return false;
    auto it = large_.find(t.getAsOpaquePointer());
    if (it != large_.end()) return it->second;
    return large_[t.getAsOpaquePointer()] = leaves(t) > native::large_leaves();
  }
  mutable std::map<const void *, bool> large_;

  // Field types of a tuple or struct.
  std::vector<Type> fields(Type t) const {
    if (auto tt = dyn_cast<TupleType>(t)) return {tt.getElems().begin(), tt.getElems().end()};
    if (auto st = dyn_cast<StructType>(t)) return structDef(st.getId()).fieldTypes;
    throw Inconsistent("field of a non-aggregate");
  }
};

bool isUnit(Type t) {
  auto tt = dyn_cast<TupleType>(t);
  return tt && tt.getElems().empty();
}

//===----------------------------------------------------------------------===//
// 1-2. Reachability and the native subset (spec/native.md §2)
//===----------------------------------------------------------------------===//

class Analysis {
public:
  Analysis(ModuleOp mod, Info &info) : mod_(mod), info_(info) {}

  // Functions reachable from the entry, in the direct emitter's order.
  std::vector<func::FuncOp> reach(func::FuncOp entry) {
    std::vector<func::FuncOp> order;
    std::set<Operation *> seen;
    std::vector<func::FuncOp> work{entry};
    while (!work.empty()) {
      func::FuncOp f = work.back();
      work.pop_back();
      if (!seen.insert(f).second) continue;
      order.push_back(f);
      if (f.isDeclaration()) {
        auto name = f->getAttrOfType<StringAttr>("pg.name");
        throw Unsupported("call of extern function `" + (name ? name.str() : f.getSymName().str()) + "`");
      }
      for (Block &b : f.getBody())
        for (Operation &op : b) {
          StringRef callee;
          if (auto c = dyn_cast<CallOp>(op)) callee = c.getCallee();
          else if (auto c = dyn_cast<ClosureOp>(op)) callee = c.getCallee();
          else continue;
          auto g = mod_.lookupSymbol<func::FuncOp>(callee);
          if (!g) throw Inconsistent("call of an unknown function");
          work.push_back(g);
        }
    }
    return order;
  }

  void type(Type t, int depth = 0) const {
    if (depth > 64) throw Unsupported("type nesting too deep");
    if (isa<IntType, BoolType, CharType, StrType>(t)) return;
    if (auto ft = dyn_cast<FloatType>(t)) {
      if (ft.getKind() == kF32 || ft.getKind() == kF64) return;
      throw Unsupported("`f16` and `bf16`");
    }
    if (auto tt = dyn_cast<TupleType>(t)) {
      for (Type e : tt.getElems()) type(e, depth + 1);
      return;
    }
    if (auto st = dyn_cast<StructType>(t)) {
      for (Type e : info_.structDef(st.getId()).fieldTypes) type(e, depth + 1);
      return;
    }
    if (auto at = dyn_cast<ArrayType>(t)) return type(at.getElem(), depth + 1);
    if (auto rt = dyn_cast<RefType>(t)) return type(rt.getPointee(), depth + 1);
    if (auto sl = dyn_cast<SlotType>(t)) return type(sl.getElem(), depth);
    if (Info::isSum(t)) {
      if (isa<FnType>(t)) {
        info_.fnSum(t);  // a type no closure has: a sum without variants
        // Such a value would contain itself.
        if (!open_.insert(t.getAsOpaquePointer()).second)
          throw Unsupported("closures that capture function values of their own type");
      }
      for (const VariantDef &v : info_.sum(t).variants)
        for (Type e : v.fields) type(e, depth + 2);
      open_.erase(t.getAsOpaquePointer());
      return;
    }
    if (isa<PtrType>(t)) throw Unsupported("raw pointers");
    if (isa<RegionType>(t)) throw Unsupported("regions");
    throw Unsupported("type");
  }

  // Structural equality is unrolled; the direct emitter bounds arrays.
  void equality(Type t) const {
    if (auto at = dyn_cast<ArrayType>(t)) {
      return equality(at.getElem());
    }
    if (isa<TupleType, StructType>(t))
      for (Type e : info_.fields(t)) equality(e);
    if (Info::isSum(t))
      for (const VariantDef &v : info_.sum(t).variants)
        for (Type e : v.fields) equality(e);
    if (isa<RefType>(t)) throw Inconsistent("equality on references");
  }

  // The entry's result is printed in the interpreter's format.
  void printable(Type t) const {
    if (isa<IntType, BoolType, CharType, StrType, FloatType, FnType>(t)) return;
    if (auto at = dyn_cast<ArrayType>(t)) {
      return printable(at.getElem());
    }
    if (isa<TupleType, StructType>(t)) {
      for (Type e : info_.fields(t)) printable(e);
      return;
    }
    if (auto et = dyn_cast<EnumType>(t)) {
      for (const VariantDef &v : info_.enumDef(et.getId()).variants)
        for (Type e : v.fields) printable(e);
      return;
    }
    throw Unsupported("printing a result of this type");
  }

  void func(func::FuncOp f) const {
    for (Type t : f.getFunctionType().getInputs()) type(t);
    for (Type t : f.getFunctionType().getResults()) type(t);
    for (Block &b : f.getBody()) {
      for (BlockArgument a : b.getArguments()) type(a.getType());
      for (Operation &op : b) {
        if (auto c = dyn_cast<pg::CmpOp>(op)) {
          StringRef p = c.getPred();
          if ((p == "eq" || p == "ne") && !isa<IntType, BoolType>(c.getLhs().getType()))
            equality(c.getLhs().getType());
          if (p != "eq" && p != "ne" && isa<BoolType>(c.getLhs().getType()))
            throw Inconsistent("ordering comparison on bool");
        }
        if (auto s = dyn_cast<SwitchOp>(op))
          if (!isa<IntType, BoolType>(s.getValue().getType())) throw Unsupported("switch on this type");
        for (Value v : op.getOperands()) type(v.getType());
        for (Value v : op.getResults()) type(v.getType());
      }
    }
  }

private:
  ModuleOp mod_;
  Info &info_;
  mutable std::set<const void *> open_;  // function types being checked
};

//===----------------------------------------------------------------------===//
// Types
//===----------------------------------------------------------------------===//

// The layout of a value in memory.
class PgTypeConverter : public TypeConverter {
public:
  PgTypeConverter(MLIRContext *ctx, const Info &info) {
    addConversion([](Type t) -> std::optional<Type> {
      if (LLVM::isCompatibleType(t)) return t;
      return std::nullopt;
    });
    addConversion([ctx](IntType t) -> Type { return IntegerType::get(ctx, t.getBits()); });
    addConversion([ctx](StrType) -> Type {  // bytes and length
      return LLVM::LLVMStructType::getLiteral(ctx, {LLVM::LLVMPointerType::get(ctx), IntegerType::get(ctx, 64)});
    });
    addConversion([ctx](CharType) -> Type { return IntegerType::get(ctx, 32); });
    addConversion([ctx](FloatType t) -> std::optional<Type> {
      if (t.getKind() == kF32) return Float32Type::get(ctx);
      if (t.getKind() == kF64) return Float64Type::get(ctx);
      return std::nullopt;
    });
    addConversion([ctx](BoolType) -> Type { return IntegerType::get(ctx, 1); });
    addConversion([ctx](RefType) -> Type { return LLVM::LLVMPointerType::get(ctx); });
    addConversion([ctx](SlotType) -> Type { return LLVM::LLVMPointerType::get(ctx); });
    addConversion([this](ArrayType t) -> std::optional<Type> {
      Type e = convertType(t.getElem());
      if (!e) return std::nullopt;
      return LLVM::LLVMArrayType::get(e, t.getLen());
    });
    addConversion([this, ctx](TupleType t) -> std::optional<Type> { return literal(ctx, t.getElems()); });
    addConversion([this, ctx, &info](StructType t) -> std::optional<Type> {
      if (t.getId() >= info.structs.size()) return std::nullopt;
      return literal(ctx, info.structs[t.getId()].fieldTypes);
    });
    // { tag, payload of variant 0, payload of variant 1, ... }: the direct
    // emitter's layout (spec/native.md §3).
    auto sum = [this, ctx, &info](Type t) -> std::optional<Type> {
      const EnumDef *d = info.findSum(t);
      if (!d) return std::nullopt;
      SmallVector<Type> out{IntegerType::get(ctx, 32)};
      for (const VariantDef &v : d->variants) {
        std::optional<Type> p = literal(ctx, v.fields);
        if (!p) return std::nullopt;
        out.push_back(*p);
      }
      return LLVM::LLVMStructType::getLiteral(ctx, out);
    };
    addConversion([sum](EnumType t) { return sum(t); });
    addConversion([sum](FnType t) { return sum(t); });
  }

private:
  std::optional<Type> literal(MLIRContext *ctx, ArrayRef<Type> elems) {
    SmallVector<Type> out;
    for (Type e : elems) {
      Type c = convertType(e);
      if (!c) return std::nullopt;
      out.push_back(c);
    }
    return LLVM::LLVMStructType::getLiteral(ctx, out);
  }
};

// The type of an operand, argument or result: a pointer for a large value.
// (Its overloads are tried last to first.)
class OperandConverter : public PgTypeConverter {
public:
  OperandConverter(MLIRContext *ctx, const Info &info) : PgTypeConverter(ctx, info) {
    addConversion([ctx, &info](Type t) -> std::optional<Type> {
      if (info.large(t)) return LLVM::LLVMPointerType::get(ctx);
      return std::nullopt;
    });
  }
};

//===----------------------------------------------------------------------===//
// 3. The module library: runtime, strings, helpers
//===----------------------------------------------------------------------===//

const char *verb(StringRef k) {
  if (k == "add") return "add";
  if (k == "sub") return "subtract";
  if (k == "mul") return "multiply";
  if (k == "div") return "divide";
  return "calculate the remainder";
}

APInt minSigned(unsigned w) { return APInt::getSignedMinValue(w); }
APInt maxSigned(unsigned w) { return APInt::getSignedMaxValue(w); }

class Lib {
public:
  Lib(ModuleOp mod, const Info &info, const TypeConverter &operands, const TypeConverter &memory)
      : mod_(mod), ctx_(mod.getContext()), info_(info), tc_(operands), mem_(memory) {}

  const Info &info() const { return info_; }
  MLIRContext *ctx() const { return ctx_; }
  Type conv(Type t) const { return tc_.convertType(t); }  // operands
  Type mem(Type t) const { return mem_.convertType(t); }   // memory
  bool large(Type t) const { return info_.large(t); }
  Type ptr() const { return LLVM::LLVMPointerType::get(ctx_); }
  Type i(unsigned w) const { return IntegerType::get(ctx_, w); }
  Type voidTy() const { return LLVM::LLVMVoidType::get(ctx_); }

  Value cint(OpBuilder &b, Location l, unsigned w, const APInt &v) const {
    return b.create<LLVM::ConstantOp>(l, i(w), b.getIntegerAttr(i(w), v.zextOrTrunc(w)));
  }
  Value cint(OpBuilder &b, Location l, unsigned w, uint64_t v) const { return cint(b, l, w, APInt(w, v)); }
  Value ones(OpBuilder &b, Location l, unsigned w) const { return cint(b, l, w, APInt::getAllOnes(w)); }
  Value ctrue(OpBuilder &b, Location l) const { return cint(b, l, 1, 1); }

  // A NUL-terminated private constant, one per distinct text.
  Value str(OpBuilder &b, Location l, StringRef s) {
    auto it = strs_.find(s.str());
    std::string name;
    if (it != strs_.end()) {
      name = it->second;
    } else {
      name = ".s." + std::to_string(strs_.size());
      OpBuilder::InsertionGuard g(b);
      b.setInsertionPointToStart(mod_.getBody());
      std::string text = s.str();
      text.push_back('\0');
      auto ty = LLVM::LLVMArrayType::get(i(8), text.size());
      auto glob = b.create<LLVM::GlobalOp>(l, ty, /*isConstant=*/true, LLVM::Linkage::Private, name,
                                           b.getStringAttr(text), /*alignment=*/0);
      glob.setUnnamedAddr(LLVM::UnnamedAddr::Global);
      strs_[s.str()] = name;
    }
    return b.create<LLVM::AddressOfOp>(l, ptr(), name);
  }

  void call(OpBuilder &b, Location l, StringRef fn, ValueRange args) const {
    b.create<LLVM::CallOp>(l, TypeRange{}, fn, args);
  }
  Value call1(OpBuilder &b, Location l, Type ret, StringRef fn, ValueRange args) const {
    return b.create<LLVM::CallOp>(l, TypeRange{ret}, fn, args).getResult();
  }

  // Trap with `msg` unless `ok` holds.
  void check(OpBuilder &b, Location l, Value ok, StringRef msg) { call(b, l, "pg.check", {ok, str(b, l, msg)}); }

  // Split an integer (zero- or sign-extended to i128) into i64 halves.
  std::pair<Value, Value> halves(OpBuilder &b, Location l, Value v, unsigned w, bool sign) const {
    Value wide = v;
    if (w < 128)
      wide = sign ? b.create<LLVM::SExtOp>(l, i(128), v).getResult() : b.create<LLVM::ZExtOp>(l, i(128), v).getResult();
    Value lo = b.create<LLVM::TruncOp>(l, i(64), wide);
    Value sh = b.create<LLVM::LShrOp>(l, wide, cint(b, l, 128, 64));
    Value hi = b.create<LLVM::TruncOp>(l, i(64), sh);
    return {lo, hi};
  }

  // An integer as i64 for indexing, after a bounds check against len.
  Value index(OpBuilder &b, Location l, Value v, unsigned w, uint64_t len) const {
    Value wide = w < 128 ? b.create<LLVM::ZExtOp>(l, i(128), v).getResult() : v;
    Value ok = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ult, wide, cint(b, l, 128, len));
    auto [lo, hi] = halves(b, l, wide, 128, false);
    call(b, l, "pg.check_index", {ok, cint(b, l, 64, len), lo, hi});
    return b.create<LLVM::TruncOp>(l, i(64), wide);
  }

  // Pointer to the place base.path, where base points to a value of pg type
  // t; returns null on a path that does not fit (the verifier excludes it).
  std::pair<Value, Type> place(OpBuilder &b, Location l, Value base, Type t, ArrayRef<int64_t> path,
                               ValueRange idx, TypeRange idxTys) const {
    size_t k = 0;
    for (int64_t step : path) {
      Type lt = mem(t);
      if (!lt) return {};
      if (step >= 0) {
        std::vector<Type> fs;
        if (auto tt = dyn_cast<TupleType>(t)) fs.assign(tt.getElems().begin(), tt.getElems().end());
        else if (auto st = dyn_cast<StructType>(t); st && st.getId() < info_.structs.size())
          fs = info_.structs[st.getId()].fieldTypes;
        if (static_cast<uint64_t>(step) >= fs.size()) return {};
        base = b.create<LLVM::GEPOp>(l, ptr(), lt, base, ArrayRef<LLVM::GEPArg>{0, static_cast<int32_t>(step)},
                                     /*inbounds=*/true);
        t = fs[step];
      } else {
        auto at = dyn_cast<ArrayType>(t);
        auto it = k < idxTys.size() ? dyn_cast<IntType>(idxTys[k]) : IntType();
        if (!at || !it) return {};
        Value n = index(b, l, idx[k], it.getBits(), at.getLen());
        ++k;
        base = b.create<LLVM::GEPOp>(l, ptr(), lt, base, ArrayRef<LLVM::GEPArg>{0, n}, /*inbounds=*/true);
        t = at.getElem();
      }
    }
    return {base, t};
  }

  // A temporary in the entry block of op's (already converted) function.
  Value entryAlloca(OpBuilder &b, Operation *op, Type lt) const {
    auto fn = op->getParentOfType<LLVM::LLVMFuncOp>();
    if (!fn) return {};
    OpBuilder::InsertionGuard g(b);
    b.setInsertionPointToStart(&fn.getBody().front());
    Value one = cint(b, op->getLoc(), 64, 1);
    return b.create<LLVM::AllocaOp>(op->getLoc(), ptr(), lt, one, 0);
  }

  // Copy a value of pg type t between two addresses.
  void copy(OpBuilder &b, Location l, Value to, Value from, Type t) const {
    Value end = b.create<LLVM::GEPOp>(l, ptr(), mem(t), b.create<LLVM::ZeroOp>(l, ptr()), ArrayRef<LLVM::GEPArg>{1});
    b.create<LLVM::MemcpyOp>(l, to, from, b.create<LLVM::PtrToIntOp>(l, i(64), end), /*isVolatile=*/false);
  }
  void write(OpBuilder &b, Location l, Value p, Value v, Type t) const {
    if (large(t)) copy(b, l, p, v, t);
    else b.create<LLVM::StoreOp>(l, v, p);
  }
  // Read the value of pg type t at p, in op's function: a large one is copied
  // into storage of its own, which nothing writes again while it is live.
  Value read(OpBuilder &b, Operation *op, Value p, Type t) const {
    if (!large(t)) return b.create<LLVM::LoadOp>(op->getLoc(), conv(t), p);
    Value s = entryAlloca(b, op, mem(t));
    if (s) copy(b, op->getLoc(), s, p, t);
    return s;
  }
  Value address(OpBuilder &b, Location l, Value v, Type t, ArrayRef<int64_t> at) const {
    SmallVector<LLVM::GEPArg> idx{0};
    for (int64_t k : at) idx.push_back(static_cast<int32_t>(k));
    return b.create<LLVM::GEPOp>(l, ptr(), mem(t), v, idx, /*inbounds=*/true);
  }
  // The part of the value v (of pg type t) at the constant indexes `at`,
  // itself of pg type pt (null: a tag). A large part of a large value is that
  // value's memory: the whole is live wherever the part is.
  Value part(OpBuilder &b, Location l, Value v, Type t, ArrayRef<int64_t> at, Type pt) const {
    if (!large(t)) return b.create<LLVM::ExtractValueOp>(l, v, at);
    Value p = address(b, l, v, t, at);
    if (pt && large(pt)) return p;
    return b.create<LLVM::LoadOp>(l, pt ? conv(pt) : i(32), p);
  }
  // Call fn, whose result has pg type ret. A large result is written by the
  // callee into storage of the caller's.
  // Every function's last argument is its depth; the callee's is one more.
  Value callFn(OpBuilder &b, Operation *op, Type ret, StringRef fn, ValueRange args) const {
    auto self = op->getParentOfType<LLVM::LLVMFuncOp>();
    if (!self) return {};
    Location l = op->getLoc();
    Value depth = b.create<LLVM::AddOp>(l, self.getBody().front().getArguments().back(), cint(b, l, 64, 1));
    SmallVector<Value> all;
    if (large(ret)) all.push_back(entryAlloca(b, op, mem(ret)));
    all.append(args.begin(), args.end());
    all.push_back(depth);
    if (!large(ret)) return call1(b, l, conv(ret), fn, all);
    Value s = all.front();
    call(b, op->getLoc(), fn, all);
    return s;
  }
  // The variant `k` of the sum type t holding `fields`.
  Value variant(OpBuilder &b, Operation *op, Type t, int64_t k, ValueRange fields, TypeRange tys) const {
    Location l = op->getLoc();
    if (large(t)) {  // the other payloads stay undefined, and are never read
      Value s = entryAlloca(b, op, mem(t));
      if (!s) return {};
      b.create<LLVM::StoreOp>(l, cint(b, l, 32, k), address(b, l, s, t, {0}));
      for (auto [j, v] : llvm::enumerate(fields))
        write(b, l, address(b, l, s, t, {k + 1, static_cast<int64_t>(j)}), v, tys[j]);
      return s;
    }
    Value acc = b.create<LLVM::ZeroOp>(l, conv(t));
    for (auto [j, v] : llvm::enumerate(fields))
      acc = b.create<LLVM::InsertValueOp>(l, acc, v, ArrayRef<int64_t>{k + 1, static_cast<int64_t>(j)});
    return b.create<LLVM::InsertValueOp>(l, acc, cint(b, l, 32, k), ArrayRef<int64_t>{0});
  }

  // Structural equality of two values of pg type t (an i1).
  Value equal(OpBuilder &b, Location l, Value x, Value y, Type t) const {
    if (isa<IntType, BoolType, CharType>(t)) return b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, x, y);
    if (isa<StrType>(t)) return call1(b, l, i(1), "pg.eq.str", {x, y});
    if (isa<FloatType>(t)) return b.create<LLVM::FCmpOp>(l, LLVM::FCmpPredicate::oeq, x, y);
    if (large(t)) return call1(b, l, i(1), memName("eq", t), {x, y});
    if (Info::isSum(t)) return call1(b, l, i(1), eqName(t), {x, y});
    std::vector<Type> fs;
    if (auto at = dyn_cast<ArrayType>(t)) fs.assign(at.getLen(), at.getElem());
    else fs = info_.fields(t);
    Value acc = ctrue(b, l);
    for (size_t k = 0; k < fs.size(); ++k) {
      Value a = b.create<LLVM::ExtractValueOp>(l, x, ArrayRef<int64_t>{static_cast<int64_t>(k)});
      Value c = b.create<LLVM::ExtractValueOp>(l, y, ArrayRef<int64_t>{static_cast<int64_t>(k)});
      acc = b.create<LLVM::AndOp>(l, acc, equal(b, l, a, c, fs[k]));
    }
    return acc;
  }

  // Build an aggregate of LLVM type lt from elements.
  Value build(OpBuilder &b, Location l, Type lt, ValueRange elems) const {
    if (elems.empty()) return b.create<LLVM::ZeroOp>(l, lt);
    Value acc = b.create<LLVM::PoisonOp>(l, lt);
    for (size_t k = 0; k < elems.size(); ++k)
      acc = b.create<LLVM::InsertValueOp>(l, acc, elems[k], ArrayRef<int64_t>{static_cast<int64_t>(k)});
    return acc;
  }

  std::string eqName(Type t) const { return "pg.eq." + info_.sumName(t); }
  std::string showName(Type t) const { return "pg.show." + info_.sumName(t); }
  std::string callName(Type t) const { return "pg.call." + info_.sumName(t); }

  // pg.call.fn<k>(value, args...): call the function a function value holds.
  // The depth argument is the callee's: this frame does not count.
  void fnCall(OpBuilder &b, Location l, FnType t) {
    if (!helpers_.insert(callName(t)).second) return;
    Type ret = t.getResult();
    bool out = large(ret);  // the result goes through a pointer
    Type R = out ? voidTy() : conv(ret);
    SmallVector<Type> params;
    if (out) params.push_back(ptr());
    params.push_back(conv(t));
    for (Type p : t.getParams()) params.push_back(conv(p));
    params.push_back(i(64));
    auto f = internal(b, l, callName(t), R, params);
    OpBuilder::InsertionGuard g(b);
    Block *entry = b.createBlock(&f.getBody(), {}, params, SmallVector<Location>(params.size(), l));
    Value v = entry->getArgument(out ? 1 : 0);
    SmallVector<APInt> keys;
    SmallVector<Block *> dests;
    for (auto [k, var] : llvm::enumerate(info_.sum(t).variants)) {
      keys.push_back(APInt(32, k));
      dests.push_back(b.createBlock(&f.getBody(), f.getBody().end()));
      SmallVector<Value> args;
      if (out) args.push_back(entry->getArgument(0));
      for (size_t j = 0; j < var.fields.size(); ++j)
        args.push_back(part(b, l, v, t, {static_cast<int64_t>(k) + 1, static_cast<int64_t>(j)}, var.fields[j]));
      for (BlockArgument x : entry->getArguments().drop_front(out ? 2 : 1)) args.push_back(x);
      if (out) {
        call(b, l, var.callee, args);
        b.create<LLVM::ReturnOp>(l, ValueRange{});
      } else {
        b.create<LLVM::ReturnOp>(l, call1(b, l, R, var.callee, args));
      }
    }
    Block *bad = b.createBlock(&f.getBody(), f.getBody().end());
    call(b, l, "pg_rt_trap", {str(b, l, "reached unreachable code (compiler bug)")});
    b.create<LLVM::UnreachableOp>(l);
    b.setInsertionPointToEnd(entry);
    Value tag = part(b, l, v, t, {0}, Type());
    SmallVector<ValueRange> none(dests.size(), ValueRange{});
    b.create<LLVM::SwitchOp>(l, tag, bad, ValueRange{}, keys, dests, none);
  }

  // ---- module-level declarations and helpers (before the conversion)

  // pg.<what>.m<k>: a helper for one large type.
  std::string memName(const char *what, Type t) const {
    auto it = memNames_.find(t.getAsOpaquePointer());
    return std::string("pg.") + what + ".m" + (it == memNames_.end() ? "?" : it->second);
  }
  std::string nameMem(const char *what, Type t) {
    memNames_.try_emplace(t.getAsOpaquePointer(), std::to_string(memNames_.size()));
    return memName(what, t);
  }

  // pg.eq.m<k>(ptr, ptr): equality of two large values, the direct emitter's
  // helper. Elements are compared in a loop, and of an enum only the active
  // variant.
  void memEq(OpBuilder &b, Location l, Type t) {
    std::string nm = nameMem("eq", t);
    if (!helpers_.insert(nm).second) return;
    std::vector<Type> parts;
    if (auto at = dyn_cast<ArrayType>(t)) parts.push_back(at.getElem());
    else if (Info::isSum(t))
      for (const VariantDef &v : info_.sum(t).variants) parts.insert(parts.end(), v.fields.begin(), v.fields.end());
    else parts = info_.fields(t);
    for (Type e : parts) enumEq(b, l, e);
    auto f = internal(b, l, nm, i(1), {ptr(), ptr()});
    f.setArgAttr(0, "llvm.readonly", b.getUnitAttr());
    f.setArgAttr(1, "llvm.readonly", b.getUnitAttr());
    OpBuilder::InsertionGuard g(b);
    Region &body = f.getBody();
    Block *entry = b.createBlock(&body, {}, {ptr(), ptr()}, {l, l});
    Value x = entry->getArgument(0), y = entry->getArgument(1);
    auto all = [&](ArrayRef<Type> fs, int64_t variant) {
      Value acc = ctrue(b, l);
      for (auto [k, e] : llvm::enumerate(fs)) {
        SmallVector<int64_t> at;
        if (variant >= 0) at.push_back(variant + 1);
        at.push_back(static_cast<int64_t>(k));
        Value p = part(b, l, x, t, at, e), q = part(b, l, y, t, at, e);
        acc = b.create<LLVM::AndOp>(l, acc, equal(b, l, p, q, e));
      }
      b.create<LLVM::ReturnOp>(l, acc);
    };
    if (isa<TupleType, StructType>(t)) return all(parts, -1);
    Block *differ = b.createBlock(&body, body.end());
    b.create<LLVM::ReturnOp>(l, cint(b, l, 1, 0));
    if (auto at = dyn_cast<ArrayType>(t)) {
      Type e = at.getElem();
      Block *head = b.createBlock(&body, body.end(), {i(64)}, {l}), *one = b.createBlock(&body, body.end());
      Block *next = b.createBlock(&body, body.end()), *same = b.createBlock(&body, body.end());
      b.create<LLVM::ReturnOp>(l, ctrue(b, l));
      b.setInsertionPointToEnd(entry);
      b.create<LLVM::BrOp>(l, ValueRange{cint(b, l, 64, 0)}, head);
      b.setInsertionPointToEnd(head);
      Value k = head->getArgument(0);
      Value more = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ult, k, cint(b, l, 64, at.getLen()));
      b.create<LLVM::CondBrOp>(l, more, one, same);
      b.setInsertionPointToEnd(one);
      auto elem = [&](Value v) -> Value {
        Value p = b.create<LLVM::GEPOp>(l, ptr(), mem(t), v, ArrayRef<LLVM::GEPArg>{0, k}, true);
        return large(e) ? p : b.create<LLVM::LoadOp>(l, conv(e), p).getResult();
      };
      Value p = elem(x), q = elem(y);
      b.create<LLVM::CondBrOp>(l, equal(b, l, p, q, e), next, differ);
      b.setInsertionPointToEnd(next);
      b.create<LLVM::BrOp>(l, ValueRange{b.create<LLVM::AddOp>(l, k, cint(b, l, 64, 1)).getResult()}, head);
      return;
    }
    Block *which = b.createBlock(&body, body.end());
    SmallVector<APInt> keys;
    SmallVector<Block *> dests;
    for (auto [k, v] : llvm::enumerate(info_.sum(t).variants)) {
      keys.push_back(APInt(32, k));
      dests.push_back(b.createBlock(&body, body.end()));
      all(v.fields, static_cast<int64_t>(k));
    }
    b.setInsertionPointToEnd(entry);
    Value ta = part(b, l, x, t, {0}, Type()), tb = part(b, l, y, t, {0}, Type());
    b.create<LLVM::CondBrOp>(l, b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, ta, tb), which, differ);
    b.setInsertionPointToEnd(which);
    SmallVector<ValueRange> none(dests.size(), ValueRange{});
    b.create<LLVM::SwitchOp>(l, ta, differ, ValueRange{}, keys, dests, none);
  }

  // Define the equality helpers of the enums, function types and large types
  // inside t.
  void enumEq(OpBuilder &b, Location l, Type t) {
    if (large(t)) return memEq(b, l, t);
    if (auto at = dyn_cast<ArrayType>(t)) return enumEq(b, l, at.getElem());
    if (isa<TupleType, StructType>(t))
      for (Type e : info_.fields(t)) enumEq(b, l, e);
    if (!Info::isSum(t) || !helpers_.insert(eqName(t)).second) return;
    const EnumDef &ed = info_.sum(t);
    for (const VariantDef &v : ed.variants)
      for (Type e : v.fields) enumEq(b, l, e);
    // Equal tags and, for the active variant only, equal payloads.
    Type T = conv(t);
    auto f = internal(b, l, eqName(t), i(1), {T, T});
    OpBuilder::InsertionGuard g(b);
    Block *entry = b.createBlock(&f.getBody(), {}, {T, T}, {l, l});
    Value x = entry->getArgument(0), y = entry->getArgument(1);
    Value ta = b.create<LLVM::ExtractValueOp>(l, x, ArrayRef<int64_t>{0});
    Value tb = b.create<LLVM::ExtractValueOp>(l, y, ArrayRef<int64_t>{0});
    Value acc = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, ta, tb);
    for (auto [k, v] : llvm::enumerate(ed.variants)) {
      if (v.fields.empty()) continue;
      Value same = ctrue(b, l);
      for (auto [j, e] : llvm::enumerate(v.fields)) {
        const int64_t at[] = {static_cast<int64_t>(k) + 1, static_cast<int64_t>(j)};
        Value p = b.create<LLVM::ExtractValueOp>(l, x, at);
        Value q = b.create<LLVM::ExtractValueOp>(l, y, at);
        same = b.create<LLVM::AndOp>(l, same, equal(b, l, p, q, e));
      }
      Value active = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, ta, cint(b, l, 32, k));
      Value ok = b.create<LLVM::SelectOp>(l, active, same, ctrue(b, l));
      acc = b.create<LLVM::AndOp>(l, acc, ok);
    }
    b.create<LLVM::ReturnOp>(l, acc);
  }
  bool defineOnce(const std::string &name) { return helpers_.insert(name).second; }

  void declareRuntime(OpBuilder &b, Location l) {
    auto decl = [&](StringRef name, Type ret, ArrayRef<Type> args, bool noreturn) {
      auto f = b.create<LLVM::LLVMFuncOp>(l, name, LLVM::LLVMFunctionType::get(ret, args), LLVM::Linkage::External);
      SmallVector<Attribute> pass;
      if (noreturn) pass.push_back(b.getStringAttr("cold")), pass.push_back(b.getStringAttr("noreturn"));
      pass.push_back(b.getStringAttr("nounwind"));
      f.setPassthroughAttr(b.getArrayAttr(pass));
    };
    decl("pg_rt_trap", voidTy(), {ptr()}, true);
    decl("pg_rt_trap_shift", voidTy(), {i(64), i(64), ptr(), i(32)}, true);
    decl("pg_rt_trap_index", voidTy(), {i(64), i(64), i(64)}, true);
    decl("pg_rt_write_str", voidTy(), {ptr(), i(64)}, false);
    decl("pg_rt_write_char", voidTy(), {i(32)}, false);
    decl("pg_rt_end_line", voidTy(), {}, false);
    decl("pg_rt_print_int", voidTy(), {i(64), i(64), i(32)}, false);
    decl("pg_rt_print_str", voidTy(), {ptr()}, false);
    Type f64 = Float64Type::get(ctx_), f32 = Float32Type::get(ctx_);
    decl("pg_rt_print_float", voidTy(), {f64, i(32)}, false);
    decl("pg_rt_print_char", voidTy(), {i(32)}, false);
    decl("pg_rt_print_text", voidTy(), {ptr(), i(64)}, false);
    decl("memcmp", i(32), {ptr(), ptr(), i(64)}, false);
    // Little-endian halves, which is how the targets store an i128.
    decl("pg_rt_udivmod128", voidTy(), {i(64), i(64), i(64), i(64), ptr()}, false);
    decl("pg_rt_int128_to_float", f64, {i(64), i(64), i(32), i(32)}, false);
    decl("pg_rt_float_to_int128", voidTy(), {f64, i(32), ptr()}, false);
    decl("pg_rt_pow", f64, {f64, f64}, false);
    decl("pg_rt_powi", f64, {f64, i(32)}, false);
    decl("pg_rt_powif", f32, {f32, i(32)}, false);
    decl("pg_rt_run", voidTy(), {ptr()}, false);
    // pg.check*(ok, ...): return when ok, otherwise call the runtime trap.
    auto checker = [&](StringRef name, StringRef rt, ArrayRef<Type> rest) {
      SmallVector<Type> args{i(1)};
      args.append(rest.begin(), rest.end());
      auto f = internal(b, l, name, voidTy(), args);
      f.setPassthroughAttr(b.getArrayAttr({b.getStringAttr("alwaysinline")}));
      OpBuilder::InsertionGuard g(b);
      Block *entry = b.createBlock(&f.getBody(), {}, args, SmallVector<Location>(args.size(), l));
      Block *bad = b.createBlock(&f.getBody());
      Block *ok = b.createBlock(&f.getBody());
      b.setInsertionPointToEnd(entry);
      b.create<LLVM::CondBrOp>(l, entry->getArgument(0), ok, bad);
      b.setInsertionPointToEnd(bad);
      call(b, l, rt, entry->getArguments().drop_front());
      b.create<LLVM::UnreachableOp>(l);
      b.setInsertionPointToEnd(ok);
      b.create<LLVM::ReturnOp>(l, ValueRange{});
    };
    stringHelpers(b, l);
    checker("pg.check", "pg_rt_trap", {ptr()});
    checker("pg.check_index", "pg_rt_trap_index", {i(64), i(64), i(64)});
    checker("pg.check_shift", "pg_rt_trap_shift", {i(64), i(64), ptr(), i(32)});
  }

  // pg.eq.str and pg.cmp.str, the direct emitter's helpers block for block.
  void stringHelpers(OpBuilder &b, Location l) {
    Type S = LLVM::LLVMStructType::getLiteral(ctx_, {ptr(), i(64)});
    auto part = [&](Value s, int64_t k) -> Value {
      return b.create<LLVM::ExtractValueOp>(l, s, ArrayRef<int64_t>{k});
    };
    using P = LLVM::ICmpPredicate;
    {
      auto f = internal(b, l, "pg.eq.str", i(1), {S, S});
      OpBuilder::InsertionGuard g(b);
      Block *entry = b.createBlock(&f.getBody(), {}, {S, S}, {l, l});
      Block *bytes = b.createBlock(&f.getBody()), *differ = b.createBlock(&f.getBody());
      Value x = entry->getArgument(0), y = entry->getArgument(1);
      b.setInsertionPointToEnd(entry);
      Value n = part(x, 1), m = part(y, 1);
      b.create<LLVM::CondBrOp>(l, b.create<LLVM::ICmpOp>(l, P::eq, n, m), bytes, differ);
      b.setInsertionPointToEnd(bytes);
      Value c = call1(b, l, i(32), "memcmp", {part(x, 0), part(y, 0), m});
      b.create<LLVM::ReturnOp>(l, b.create<LLVM::ICmpOp>(l, P::eq, c, cint(b, l, 32, 0)).getResult());
      b.setInsertionPointToEnd(differ);
      b.create<LLVM::ReturnOp>(l, cint(b, l, 1, 0));
    }
    auto f = internal(b, l, "pg.cmp.str", i(32), {S, S});
    OpBuilder::InsertionGuard g(b);
    Block *entry = b.createBlock(&f.getBody(), {}, {S, S}, {l, l});
    Value x = entry->getArgument(0), y = entry->getArgument(1);
    Value n = part(x, 1), m = part(y, 1);
    Value shorter = b.create<LLVM::ICmpOp>(l, P::ult, n, m), longer = b.create<LLVM::ICmpOp>(l, P::ugt, n, m);
    Value min = b.create<LLVM::SelectOp>(l, shorter, n, m);
    Value c = call1(b, l, i(32), "memcmp", {part(x, 0), part(y, 0), min});
    Value len = b.create<LLVM::SelectOp>(l, shorter, ones(b, l, 32), b.create<LLVM::ZExtOp>(l, i(32), longer));
    Value same = b.create<LLVM::ICmpOp>(l, P::eq, c, cint(b, l, 32, 0));
    b.create<LLVM::ReturnOp>(l, b.create<LLVM::SelectOp>(l, same, len, c).getResult());
  }

  // An internal function, always created at module scope (callers may be
  // positioned inside a function body).
  LLVM::LLVMFuncOp internal(OpBuilder &b, Location l, StringRef name, Type ret, ArrayRef<Type> args) {
    OpBuilder::InsertionGuard g(b);
    b.setInsertionPointToEnd(mod_.getBody());
    return b.create<LLVM::LLVMFuncOp>(l, name, LLVM::LLVMFunctionType::get(ret, args), LLVM::Linkage::Internal);
  }

  // The integer part of the double x, clamped to i128 or u128 (NaN: 0).
  Value floatToInt128(OpBuilder &b, Location l, Value x, bool sg) {
    if (helpers_.insert("pg.float_to_int128").second) {
      Type f64 = Float64Type::get(ctx_);
      auto f = internal(b, l, "pg.float_to_int128", i(128), {f64, i(32)});
      OpBuilder::InsertionGuard g(b);
      Block *entry = b.createBlock(&f.getBody(), {}, {f64, i(32)}, {l, l});
      b.setInsertionPointToEnd(entry);
      Value out = b.create<LLVM::AllocaOp>(l, ptr(), i(128), cint(b, l, 64, 1), 0);
      call(b, l, "pg_rt_float_to_int128", {entry->getArgument(0), entry->getArgument(1), out});
      b.create<LLVM::ReturnOp>(l, b.create<LLVM::LoadOp>(l, i(128), out));
    }
    return call1(b, l, i(128), "pg.float_to_int128", {x, cint(b, l, 32, sg)});
  }

  // 128-bit `udiv`, `urem`, `sdiv`, `srem` (truncating, as LLVM's): one 64-bit
  // division when both operands fit, otherwise the runtime.
  std::string div128(OpBuilder &b, Location l, StringRef op) {
    std::string nm = "pg." + op.str() + "128";
    if (!helpers_.insert(nm).second) return nm;
    Type T = i(128), pair = LLVM::LLVMStructType::getLiteral(ctx_, {T, T});
    if (helpers_.insert("pg.udivmod128").second) {
      auto f = internal(b, l, "pg.udivmod128", pair, {T, T});
      OpBuilder::InsertionGuard g(b);
      Type two = LLVM::LLVMArrayType::get(T, 2), w64 = i(64);
      Block *entry = b.createBlock(&f.getBody(), {}, {T, T}, {l, l});
      Block *small = b.createBlock(&f.getBody()), *full = b.createBlock(&f.getBody());
      Block *done = b.createBlock(&f.getBody(), {}, {T, T}, {l, l});
      Value n = entry->getArgument(0), d = entry->getArgument(1);
      b.setInsertionPointToEnd(entry);
      Value out = b.create<LLVM::AllocaOp>(l, ptr(), two, cint(b, l, 64, 1), 0);
      Value nl = b.create<LLVM::TruncOp>(l, w64, n), dl = b.create<LLVM::TruncOp>(l, w64, d);
      Value fits = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ult, b.create<LLVM::OrOp>(l, n, d),
                                          cint(b, l, 128, APInt::getOneBitSet(128, 64)));
      b.create<LLVM::CondBrOp>(l, fits, small, full);
      b.setInsertionPointToEnd(small);
      Value q1 = b.create<LLVM::ZExtOp>(l, T, b.create<LLVM::UDivOp>(l, nl, dl));
      Value r1 = b.create<LLVM::ZExtOp>(l, T, b.create<LLVM::URemOp>(l, nl, dl));
      b.create<LLVM::BrOp>(l, ValueRange{q1, r1}, done);
      b.setInsertionPointToEnd(full);
      auto high = [&](Value v) -> Value {
        return b.create<LLVM::TruncOp>(l, w64, b.create<LLVM::LShrOp>(l, v, cint(b, l, 128, 64)));
      };
      Value nh = high(n), dh = high(d);
      call(b, l, "pg_rt_udivmod128", {nl, nh, dl, dh, out});
      Value q2 = b.create<LLVM::LoadOp>(l, T, out);
      Value rp = b.create<LLVM::GEPOp>(l, ptr(), two, out, ArrayRef<LLVM::GEPArg>{0, 1}, true);
      Value r2 = b.create<LLVM::LoadOp>(l, T, rp);
      b.create<LLVM::BrOp>(l, ValueRange{q2, r2}, done);
      b.setInsertionPointToEnd(done);
      Value res = b.create<LLVM::InsertValueOp>(l, b.create<LLVM::PoisonOp>(l, pair), done->getArgument(0),
                                                ArrayRef<int64_t>{0});
      res = b.create<LLVM::InsertValueOp>(l, res, done->getArgument(1), ArrayRef<int64_t>{1});
      b.create<LLVM::ReturnOp>(l, res);
    }
    auto f = internal(b, l, nm, T, {T, T});
    OpBuilder::InsertionGuard g(b);
    Block *entry = b.createBlock(&f.getBody(), {}, {T, T}, {l, l});
    Value a = entry->getArgument(0), d = entry->getArgument(1), v;
    bool sgn = op[0] == 's', quot = op.contains("div");
    if (sgn) {
      // |x| as unsigned (|MIN| = 2^127 is exact); the quotient is negative
      // when the signs differ, the remainder takes the dividend's sign.
      Value zero = cint(b, l, 128, 0);
      Value an = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::slt, a, zero);
      Value bn = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::slt, d, zero);
      Value ua = b.create<LLVM::SelectOp>(l, an, b.create<LLVM::SubOp>(l, zero, a), a);
      Value ub = b.create<LLVM::SelectOp>(l, bn, b.create<LLVM::SubOp>(l, zero, d), d);
      Value qr = call1(b, l, pair, "pg.udivmod128", {ua, ub});
      if (quot) {
        Value uq = b.create<LLVM::ExtractValueOp>(l, qr, ArrayRef<int64_t>{0});
        Value neg = b.create<LLVM::XOrOp>(l, an, bn);
        v = b.create<LLVM::SelectOp>(l, neg, b.create<LLVM::SubOp>(l, zero, uq), uq);
      } else {
        Value ur = b.create<LLVM::ExtractValueOp>(l, qr, ArrayRef<int64_t>{1});
        v = b.create<LLVM::SelectOp>(l, an, b.create<LLVM::SubOp>(l, zero, ur), ur);
      }
    } else {
      Value qr = call1(b, l, pair, "pg.udivmod128", {a, d});
      v = b.create<LLVM::ExtractValueOp>(l, qr, ArrayRef<int64_t>{quot ? 0 : 1});
    }
    b.create<LLVM::ReturnOp>(l, v);
    return nm;
  }

  // `x ** y` with the interpreter's semantics (the direct emitter's helper):
  // an exponent beyond u32 traps unless the base is an unsigned 0 or 1;
  // otherwise the exact power must fit. 0, 1 and -1 are answered directly,
  // and |x| >= 2 overflows within the type's width, bounding the loop.
  std::string pow(OpBuilder &b, Location l, IntType t, IntType e) {
    std::string nm = "pg.pow." + t.getKindName().str() + "." + e.getKindName().str();
    if (!helpers_.insert(nm).second) return nm;
    unsigned w = t.getBits(), ew = e.getBits();
    bool sg = t.isSigned();
    Type T = i(w), E = i(ew), pair = LLVM::LLVMStructType::getLiteral(ctx_, {T, i(1)});
    std::string msg = "attempt to exponentiate with overflow (`" + t.getKindName().str() + "`)";
    auto f = internal(b, l, nm, T, {T, E});
    OpBuilder::InsertionGuard g(b);
    Region &body = f.getBody();
    Block *entry = b.createBlock(&body, {}, {T, E}, {l, l});
    Block *hugeE = b.createBlock(&body), *retX = sg ? nullptr : b.createBlock(&body);
    Block *trap = b.createBlock(&body), *norm = b.createBlock(&body), *ret1 = b.createBlock(&body);
    Block *c0 = b.createBlock(&body), *ret0 = b.createBlock(&body), *c1 = b.createBlock(&body);
    Block *cm1 = b.createBlock(&body), *parity = sg ? b.createBlock(&body) : nullptr;
    Block *loop = b.createBlock(&body, {}, {T, i(32)}, {l, l});
    Block *bodyB = b.createBlock(&body), *out = b.createBlock(&body);
    Value x = entry->getArgument(0), y = entry->getArgument(1);
    b.setInsertionPointToEnd(entry);
    Value y128 = ew < 128 ? b.create<LLVM::ZExtOp>(l, i(128), y).getResult() : y;
    Value huge = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ugt, y128, cint(b, l, 128, 4294967295ull));
    b.create<LLVM::CondBrOp>(l, huge, hugeE, norm);
    b.setInsertionPointToEnd(hugeE);
    if (sg) {
      b.create<LLVM::BrOp>(l, ValueRange{}, trap);
    } else {
      Value small = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ule, x, cint(b, l, w, 1));
      b.create<LLVM::CondBrOp>(l, small, retX, trap);
      b.setInsertionPointToEnd(retX);
      b.create<LLVM::ReturnOp>(l, x);
    }
    b.setInsertionPointToEnd(trap);
    call(b, l, "pg_rt_trap", {str(b, l, msg)});
    b.create<LLVM::UnreachableOp>(l);
    b.setInsertionPointToEnd(norm);
    Value ex = b.create<LLVM::TruncOp>(l, i(32), y128);
    Value ez = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, ex, cint(b, l, 32, 0));
    b.create<LLVM::CondBrOp>(l, ez, ret1, c0);
    b.setInsertionPointToEnd(ret1);
    b.create<LLVM::ReturnOp>(l, cint(b, l, w, 1));
    b.setInsertionPointToEnd(c0);
    Value x0 = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, x, cint(b, l, w, 0));
    b.create<LLVM::CondBrOp>(l, x0, ret0, c1);
    b.setInsertionPointToEnd(ret0);
    b.create<LLVM::ReturnOp>(l, cint(b, l, w, 0));
    b.setInsertionPointToEnd(c1);
    Value x1 = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, x, cint(b, l, w, 1));
    b.create<LLVM::CondBrOp>(l, x1, ret1, cm1);
    b.setInsertionPointToEnd(cm1);
    Value one = cint(b, l, w, 1);
    if (sg) {
      Value xm1 = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, x, ones(b, l, w));
      b.create<LLVM::CondBrOp>(l, xm1, parity, ValueRange{}, loop, ValueRange{one, ex});
      b.setInsertionPointToEnd(parity);
      Value odd = b.create<LLVM::TruncOp>(l, i(1), ex);
      b.create<LLVM::ReturnOp>(l, b.create<LLVM::SelectOp>(l, odd, ones(b, l, w), cint(b, l, w, 1)).getResult());
    } else {
      b.create<LLVM::BrOp>(l, ValueRange{one, ex}, loop);
    }
    b.setInsertionPointToEnd(loop);
    Value acc = loop->getArgument(0), k = loop->getArgument(1);
    Value p = sg ? b.create<LLVM::SMulWithOverflowOp>(l, pair, acc, x).getResult()
                 : b.create<LLVM::UMulWithOverflowOp>(l, pair, acc, x).getResult();
    Value ov = b.create<LLVM::ExtractValueOp>(l, p, ArrayRef<int64_t>{1});
    b.create<LLVM::CondBrOp>(l, ov, trap, bodyB);
    b.setInsertionPointToEnd(bodyB);
    Value acc2 = b.create<LLVM::ExtractValueOp>(l, p, ArrayRef<int64_t>{0});
    Value k2 = b.create<LLVM::SubOp>(l, k, cint(b, l, 32, 1));
    Value done = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, k2, cint(b, l, 32, 0));
    b.create<LLVM::CondBrOp>(l, done, out, ValueRange{}, loop, ValueRange{acc2, k2});
    b.setInsertionPointToEnd(out);
    b.create<LLVM::ReturnOp>(l, acc2);
    return nm;
  }

  // Fill an array of more than 64 elements with one value (a loop, as the
  // direct emitter's `repeat`): pg.fill.<n>(ptr dst, elem).
  std::string fill(OpBuilder &b, Location l, ArrayType t) {
    Type at = mem(t), et = conv(t.getElem());
    auto key = fills_.find(at.getAsOpaquePointer());
    if (key != fills_.end()) return key->second;
    std::string nm = "pg.fill." + std::to_string(fills_.size());
    fills_[at.getAsOpaquePointer()] = nm;
    // Not inlined: LLVM would unroll the loops of nested fills and split the
    // arrays into thousands of variables, which took it minutes.
    auto f = internal(b, l, nm, voidTy(), {ptr(), et});
    f.setPassthroughAttr(b.getArrayAttr({b.getStringAttr("noinline")}));
    f.setArgAttr(0, "llvm.noalias", b.getUnitAttr());
    f.setArgAttr(0, "llvm.nocapture", b.getUnitAttr());
    if (large(t.getElem()))
      for (const char *a : {"llvm.noalias", "llvm.nocapture", "llvm.readonly"}) f.setArgAttr(1, a, b.getUnitAttr());
    OpBuilder::InsertionGuard g(b);
    Block *entry = b.createBlock(&f.getBody(), {}, {ptr(), et}, {l, l});
    Block *head = b.createBlock(&f.getBody(), {}, {i(64)}, {l});
    Block *body = b.createBlock(&f.getBody()), *done = b.createBlock(&f.getBody());
    b.setInsertionPointToEnd(entry);
    b.create<LLVM::BrOp>(l, ValueRange{cint(b, l, 64, 0)}, head);
    b.setInsertionPointToEnd(head);
    Value k = head->getArgument(0);
    Value more = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ult, k, cint(b, l, 64, t.getLen()));
    b.create<LLVM::CondBrOp>(l, more, body, done);
    b.setInsertionPointToEnd(body);
    Value p = b.create<LLVM::GEPOp>(l, ptr(), at, entry->getArgument(0), ArrayRef<LLVM::GEPArg>{0, k}, true);
    write(b, l, p, entry->getArgument(1), t.getElem());
    b.create<LLVM::BrOp>(l, ValueRange{b.create<LLVM::AddOp>(l, k, cint(b, l, 64, 1)).getResult()}, head);
    b.setInsertionPointToEnd(done);
    b.create<LLVM::ReturnOp>(l, ValueRange{});
    return nm;
  }

  // Functions that compare their depth with the limit (call_depth.hpp).
  std::set<std::string> checksDepth;
  // Function results (pg types), for calls.
  std::map<std::string, Type> rets;

private:
  ModuleOp mod_;
  MLIRContext *ctx_;
  const Info &info_;
  const TypeConverter &tc_, &mem_;
  std::map<std::string, std::string> strs_;
  std::map<const void *, std::string> memNames_;
  std::set<std::string> helpers_;
  std::map<const void *, std::string> fills_;
};

//===----------------------------------------------------------------------===//
// 4. Conversion patterns
//===----------------------------------------------------------------------===//

template <typename Op>
struct Pat : OpConversionPattern<Op> {
  Pat(const TypeConverter &tc, MLIRContext *ctx, Lib &lib) : OpConversionPattern<Op>(tc, ctx), lib(lib) {}
  Lib &lib;
  Type conv(Type t) const { return this->getTypeConverter()->convertType(t); }
};

// func.func -> llvm.func (internal), with the call-depth check.
struct FuncLowering : Pat<func::FuncOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(func::FuncOp f, OpAdaptor, ConversionPatternRewriter &rw) const override {
    FunctionType ft = f.getFunctionType();
    if (ft.getNumResults() != 1 || f.isDeclaration()) return rw.notifyMatchFailure(f, "not a Pegasus function");
    TypeConverter::SignatureConversion sig(ft.getNumInputs());
    bool out = lib.large(ft.getResult(0));
    if (out) sig.addInputs(lib.ptr());  // where the result goes
    for (auto [k, t] : llvm::enumerate(ft.getInputs())) {
      Type c = conv(t);
      if (!c) return failure();
      sig.addInputs(k, c);
    }
    sig.addInputs(lib.i(64));  // its call depth
    Type ret = out ? lib.voidTy() : conv(ft.getResult(0));
    if (!ret) return failure();
    auto lf = rw.create<LLVM::LLVMFuncOp>(f.getLoc(), f.getSymName(),
                                          LLVM::LLVMFunctionType::get(ret, sig.getConvertedTypes()),
                                          LLVM::Linkage::Internal);
    // Large arguments are read-only storage of the caller's, a large result
    // goes to storage the caller provides.
    auto attr = [&](unsigned k, StringRef name) { lf.setArgAttr(k, name, rw.getUnitAttr()); };
    if (out) attr(0, "llvm.noalias"), attr(0, "llvm.nocapture");
    for (auto [k, t] : llvm::enumerate(ft.getInputs()))
      if (unsigned n = k + (out ? 1 : 0); lib.large(t))
        attr(n, "llvm.noalias"), attr(n, "llvm.nocapture"), attr(n, "llvm.readonly");
    rw.inlineRegionBefore(f.getBody(), lf.getBody(), lf.end());
    FailureOr<Block *> entry = rw.convertRegionTypes(&lf.getBody(), *getTypeConverter(), &sig);
    if (failed(entry)) return failure();
    // Call depth (spec/native.md §4): the interpreter's limit, same message.
    Location l = f.getLoc();
    rw.setInsertionPointToStart(*entry);
    if (lib.checksDepth.count(f.getSymName().str())) {
      Value ok = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ule, (*entry)->getArguments().back(),
                                         lib.cint(rw, l, 64, native::kMaxDepth));
      lib.check(rw, l, ok, "stack overflow (call depth limit reached)");
    }
    rw.eraseOp(f);
    return success();
  }
};

struct ConstLowering : Pat<ConstOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(ConstOp op, OpAdaptor, ConversionPatternRewriter &rw) const override {
    Location l = op.getLoc();
    if (auto it = dyn_cast<IntType>(op.getType())) {
      auto v = dyn_cast<IntegerAttr>(op.getValue());
      if (!v) return failure();
      rw.replaceOp(op, lib.cint(rw, l, it.getBits(), v.getValue()));
      return success();
    }
    if (isa<StrType>(op.getType())) {
      auto v = dyn_cast<StringAttr>(op.getValue());
      Type lt = conv(op.getType());
      if (!v || !lt) return failure();
      Value p = lib.str(rw, l, v.getValue()), n = lib.cint(rw, l, 64, v.getValue().size());
      rw.replaceOp(op, lib.build(rw, l, lt, {p, n}));
      return success();
    }
    if (isa<CharType>(op.getType())) {
      auto v = dyn_cast<IntegerAttr>(op.getValue());
      if (!v) return failure();
      rw.replaceOp(op, lib.cint(rw, l, 32, v.getValue()));
      return success();
    }
    if (auto ft = dyn_cast<FloatType>(op.getType())) {
      // The attribute holds the bits of an f64; an f32 constant is rounded to
      // its type (the interpreter's `as f32`).
      auto v = dyn_cast<IntegerAttr>(op.getValue());
      Type lt = conv(ft);
      if (!v || !lt || v.getValue().getBitWidth() != 64) return failure();
      APFloat f(APFloat::IEEEdouble(), v.getValue());
      bool lost = false;
      if (ft.getKind() == kF32) f.convert(APFloat::IEEEsingle(), APFloat::rmNearestTiesToEven, &lost);
      rw.replaceOpWithNewOp<LLVM::ConstantOp>(op, lt, rw.getFloatAttr(lt, f));
      return success();
    }
    if (isa<BoolType>(op.getType())) {
      auto v = dyn_cast<BoolAttr>(op.getValue());
      if (!v) return failure();
      rw.replaceOp(op, lib.cint(rw, l, 1, v.getValue() ? 1 : 0));
      return success();
    }
    return failure();
  }
};

struct BinLowering : Pat<BinOp> {
  using Pat::Pat;

  // The integer constant `v` is, in its own width.
  static bool constant(Value v, APInt &c) {
    auto op = v.getDefiningOp<ConstOp>();
    auto n = op ? dyn_cast<IntegerAttr>(op.getValue()) : IntegerAttr();
    auto t = dyn_cast<IntType>(v.getType());
    if (!n || !t) return false;
    c = n.getValue().zextOrTrunc(t.getBits());
    return true;
  }

  // IEEE 754 arithmetic, never fast-math. `%` and `**` are computed in f64
  // and rounded, as the interpreter does.
  LogicalResult floats(BinOp op, OpAdaptor a, FloatType ft, ConversionPatternRewriter &rw) const {
    Location l = op.getLoc();
    Value x = a.getLhs(), y = a.getRhs();
    StringRef k = op.getKind();
    if (op.getOv() != "trap") return failure();
    bool f32 = ft.getKind() == kF32;
    Type f64 = Float64Type::get(rw.getContext()), T = conv(ft);
    auto wide = [&](Value v) -> Value { return f32 ? rw.create<LLVM::FPExtOp>(l, f64, v).getResult() : v; };
    auto narrow = [&](Value v) -> Value { return f32 ? rw.create<LLVM::FPTruncOp>(l, T, v).getResult() : v; };
    Value r;
    if (k == "add") r = rw.create<LLVM::FAddOp>(l, x, y);
    else if (k == "sub") r = rw.create<LLVM::FSubOp>(l, x, y);
    else if (k == "mul") r = rw.create<LLVM::FMulOp>(l, x, y);
    else if (k == "div") r = rw.create<LLVM::FDivOp>(l, x, y);
    else if (k == "rem") {
      Value p = wide(x), q = wide(y);
      r = narrow(rw.create<LLVM::FRemOp>(l, p, q));
    } else if (k == "pow" && isa<FloatType>(op.getRhs().getType())) {
      Value p = wide(x), q = wide(y);
      r = narrow(lib.call1(rw, l, f64, "pg_rt_pow", {p, q}));
    } else if (k == "pow") {
      auto et = dyn_cast<IntType>(op.getRhs().getType());
      if (!et) return failure();
      unsigned w = et.getBits();
      Value e = y;
      if (w >= 32) {
        // The exponent must fit an i32.
        if (w > 32) e = rw.create<LLVM::TruncOp>(l, lib.i(32), y);
        Value ok;
        if (et.isSigned()) {
          Value back = w > 32 ? rw.create<LLVM::SExtOp>(l, lib.i(w), e).getResult() : y;
          ok = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, back, y);
        } else {
          ok = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ule, y, lib.cint(rw, l, w, 2147483647));
        }
        lib.check(rw, l, ok, "float exponent out of range for powi");
      } else {
        e = et.isSigned() ? rw.create<LLVM::SExtOp>(l, lib.i(32), y).getResult()
                          : rw.create<LLVM::ZExtOp>(l, lib.i(32), y).getResult();
      }
      r = lib.call1(rw, l, T, f32 ? "pg_rt_powif" : "pg_rt_powi", {x, e});
    } else {
      return failure();
    }
    rw.replaceOp(op, r);
    return success();
  }

  LogicalResult matchAndRewrite(BinOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Location l = op.getLoc();
    Value x = a.getLhs(), y = a.getRhs();
    StringRef k = op.getKind(), ov = op.getOv();
    Type pt = op.getLhs().getType();
    if (isa<BoolType>(pt)) {
      if (k == "and") rw.replaceOpWithNewOp<LLVM::AndOp>(op, x, y);
      else if (k == "or") rw.replaceOpWithNewOp<LLVM::OrOp>(op, x, y);
      else if (k == "xor") rw.replaceOpWithNewOp<LLVM::XOrOp>(op, x, y);
      else return failure();
      return success();
    }
    if (auto ft = dyn_cast<FloatType>(pt)) return floats(op, a, ft, rw);
    auto it = dyn_cast<IntType>(pt);
    if (!it) return failure();
    unsigned w = it.getBits();
    bool sg = it.isSigned();
    Type T = lib.i(w);
    std::string tyname = it.getKindName().str();
    std::string ovmsg = std::string("attempt to ") + verb(k) + " with overflow (`" + tyname + "`)";
    Value r;
    if (k == "and") r = rw.create<LLVM::AndOp>(l, x, y);
    else if (k == "or") r = rw.create<LLVM::OrOp>(l, x, y);
    else if (k == "xor") r = rw.create<LLVM::XOrOp>(l, x, y);
    else if (k == "add" || k == "sub" || k == "mul") {
      if (ov == "wrap") {
        if (k == "add") r = rw.create<LLVM::AddOp>(l, x, y);
        else if (k == "sub") r = rw.create<LLVM::SubOp>(l, x, y);
        else r = rw.create<LLVM::MulOp>(l, x, y);
      } else if (ov == "sat" && k != "mul") {
        if (k == "add") r = sg ? rw.create<LLVM::SAddSat>(l, T, x, y).getResult() : rw.create<LLVM::UAddSat>(l, T, x, y).getResult();
        else r = sg ? rw.create<LLVM::SSubSat>(l, T, x, y).getResult() : rw.create<LLVM::USubSat>(l, T, x, y).getResult();
      } else {
        Type pair = LLVM::LLVMStructType::getLiteral(rw.getContext(), {T, lib.i(1)});
        // With a constant operand the overflow is a comparison of the other
        // one: cheaper than a double-width product, and LLVM can combine it
        // with other comparisons. (For a signed sum the flag is cheaper.)
        APInt c;
        Value x0 = x;
        bool cy = constant(op.getRhs(), c), cm = k == "mul" && (cy || constant(op.getLhs(), c)) && !c.isZero() && !(sg && c.isAllOnes());
        Value p, o, v;
        if (cm) {
          if (!cy) x0 = y;
          APInt mx = sg ? APInt::getSignedMaxValue(w) : APInt::getMaxValue(w), mn = sg ? APInt::getSignedMinValue(w) : APInt(w, 0);
          APInt hi = sg ? (c.isNegative() ? mn : mx).sdiv(c) : mx.udiv(c), lo = sg ? (c.isNegative() ? mx : mn).sdiv(c) : mn;
          Value d = sg ? rw.create<LLVM::SubOp>(l, x0, lib.cint(rw, l, w, lo)).getResult() : x0;
          o = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ugt, d, lib.cint(rw, l, w, hi - lo));
          v = rw.create<LLVM::MulOp>(l, x, y);
        } else if (k == "add" && !sg && (cy || constant(op.getLhs(), c))) {
          o = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ugt, cy ? x : y, lib.cint(rw, l, w, ~c));
          v = rw.create<LLVM::AddOp>(l, x, y);
        } else if (k == "sub" && !sg && cy) {
          o = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ult, x, lib.cint(rw, l, w, c));
          v = rw.create<LLVM::SubOp>(l, x, y);
        } else if (k == "add") p = sg ? rw.create<LLVM::SAddWithOverflowOp>(l, pair, x, y).getResult() : rw.create<LLVM::UAddWithOverflowOp>(l, pair, x, y).getResult();
        else if (k == "sub") p = sg ? rw.create<LLVM::SSubWithOverflowOp>(l, pair, x, y).getResult() : rw.create<LLVM::USubWithOverflowOp>(l, pair, x, y).getResult();
        else p = sg ? rw.create<LLVM::SMulWithOverflowOp>(l, pair, x, y).getResult() : rw.create<LLVM::UMulWithOverflowOp>(l, pair, x, y).getResult();
        if (p) {
          o = rw.create<LLVM::ExtractValueOp>(l, p, ArrayRef<int64_t>{1});
          v = rw.create<LLVM::ExtractValueOp>(l, p, ArrayRef<int64_t>{0});
        }
        if (ov == "trap") {
          lib.check(rw, l, rw.create<LLVM::XOrOp>(l, o, lib.ctrue(rw, l)), ovmsg);
          r = v;
        } else {
          // Saturating multiply: on overflow the sign of the true product decides.
          Value bound;
          if (sg) {
            Value zero = lib.cint(rw, l, w, 0);
            Value na = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::slt, x, zero);
            Value nb = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::slt, y, zero);
            Value neg = rw.create<LLVM::XOrOp>(l, na, nb);
            bound = rw.create<LLVM::SelectOp>(l, neg, lib.cint(rw, l, w, minSigned(w)), lib.cint(rw, l, w, maxSigned(w)));
          } else {
            bound = lib.ones(rw, l, w);
          }
          r = rw.create<LLVM::SelectOp>(l, o, bound, v);
        }
      }
    } else if (k == "div" || k == "rem") {
      bool div = k == "div";
      APInt d;
      bool cd = constant(op.getRhs(), d);  // most divisors: nothing to check
      if (!cd || d.isZero()) {
        Value nz = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ne, y, lib.cint(rw, l, w, 0));
        lib.check(rw, l, nz, div ? "attempt to divide by zero" : "attempt to calculate the remainder with a divisor of zero");
      }
      // An unsigned division by a constant power of two is a shift.
      if (auto c = op.getRhs().getDefiningOp<ConstOp>(); c && w == 128 && !sg)
        if (auto n = dyn_cast<IntegerAttr>(c.getValue()); n && n.getValue().isPowerOf2()) {
          APInt p = n.getValue().zextOrTrunc(128);
          r = div ? rw.create<LLVM::LShrOp>(l, x, lib.cint(rw, l, 128, p.logBase2())).getResult()
                  : rw.create<LLVM::AndOp>(l, x, lib.cint(rw, l, 128, p - 1)).getResult();
          rw.replaceOp(op, r);
          return success();
        }
      // 128-bit division goes through the IR helper (spec/native.md §3).
      auto divide = [&](StringRef name, Value p, Value q) -> Value {
        if (w == 128) return lib.call1(rw, l, T, lib.div128(rw, l, name), {p, q});
        if (name == "udiv") return rw.create<LLVM::UDivOp>(l, p, q);
        if (name == "urem") return rw.create<LLVM::URemOp>(l, p, q);
        if (name == "sdiv") return rw.create<LLVM::SDivOp>(l, p, q);
        return rw.create<LLVM::SRemOp>(l, p, q);
      };
      if (!sg) {
        r = divide(div ? "udiv" : "urem", x, y);
      } else if (cd && !d.isAllOnes()) {
        r = divide(div ? "sdiv" : "srem", x, y);
      } else {
        Value m1 = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, y, lib.ones(rw, l, w));
        if (div) {
          Value isMin = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, x, lib.cint(rw, l, w, minSigned(w)));
          Value bad = rw.create<LLVM::AndOp>(l, isMin, m1);
          lib.check(rw, l, rw.create<LLVM::XOrOp>(l, bad, lib.ctrue(rw, l)), ovmsg);
          r = divide("sdiv", x, y);
        } else {
          // MIN % -1 = 0 (Phase 0 §7); x % 1 = 0 as well, and srem by -1 is UB.
          Value sb = rw.create<LLVM::SelectOp>(l, m1, lib.cint(rw, l, w, 1), y);
          r = divide("srem", x, sb);
        }
      }
    } else if (k == "shl" || k == "shr") {
      auto bt = dyn_cast<IntType>(op.getRhs().getType());
      if (!bt) return failure();
      unsigned bw = bt.getBits();
      Value ok = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ult, y, lib.cint(rw, l, bw, w));
      auto [lo, hi] = lib.halves(rw, l, y, bw, false);
      lib.call(rw, l, "pg.check_shift", {ok, lo, hi, lib.str(rw, l, tyname), lib.cint(rw, l, 32, w)});
      Value amt = y;
      if (bw > w) amt = rw.create<LLVM::TruncOp>(l, T, y);
      else if (bw < w) amt = rw.create<LLVM::ZExtOp>(l, T, y);
      if (k == "shl") r = rw.create<LLVM::ShlOp>(l, x, amt);
      else if (sg) r = rw.create<LLVM::AShrOp>(l, x, amt);
      else r = rw.create<LLVM::LShrOp>(l, x, amt);
    } else if (k == "pow") {
      auto et = dyn_cast<IntType>(op.getRhs().getType());
      if (!et) return failure();
      r = lib.call1(rw, l, T, lib.pow(rw, l, it, et), {x, y});
    } else {
      return failure();
    }
    rw.replaceOp(op, r);
    return success();
  }
};

struct UnLowering : Pat<UnOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(UnOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Location l = op.getLoc();
    Value x = a.getOperand();
    StringRef k = op.getKind();
    if (k == "len") {
      rw.replaceOpWithNewOp<LLVM::ExtractValueOp>(op, x, ArrayRef<int64_t>{1});
      return success();
    }
    if (k == "not") {
      rw.replaceOpWithNewOp<LLVM::XOrOp>(op, x, lib.ctrue(rw, l));
      return success();
    }
    if (isa<FloatType>(op.getOperand().getType())) {
      if (k != "neg") return failure();
      rw.replaceOpWithNewOp<LLVM::FNegOp>(op, x);
      return success();
    }
    unsigned w = isa<BoolType>(op.getOperand().getType()) ? 1 : 0;
    auto it = dyn_cast<IntType>(op.getOperand().getType());
    if (it) w = it.getBits();
    if (!w) return failure();
    if (k == "bitnot") {
      rw.replaceOpWithNewOp<LLVM::XOrOp>(op, x, lib.ones(rw, l, w));
      return success();
    }
    if (k != "neg" || !it) return failure();
    std::string msg = "attempt to negate with overflow (`" + it.getKindName().str() + "`)";
    Value ok = it.isSigned()
                   ? rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ne, x, lib.cint(rw, l, w, minSigned(w))).getResult()
                   : lib.cint(rw, l, 1, 0);
    lib.check(rw, l, ok, msg);
    rw.replaceOpWithNewOp<LLVM::SubOp>(op, lib.cint(rw, l, w, 0), x);
    return success();
  }
};

struct CmpLowering : Pat<pg::CmpOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(pg::CmpOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Location l = op.getLoc();
    Type t = op.getLhs().getType();
    StringRef p = op.getPred();
    Value x = a.getLhs(), y = a.getRhs();
    if (isa<FloatType>(t)) {
      // Ordered comparisons: false when an operand is NaN, except `!=`.
      using P = LLVM::FCmpPredicate;
      P pr = p == "eq" ? P::oeq : p == "ne" ? P::une : p == "lt" ? P::olt : p == "le" ? P::ole : p == "gt" ? P::ogt : P::oge;
      rw.replaceOpWithNewOp<LLVM::FCmpOp>(op, pr, x, y);
      return success();
    }
    if (p == "eq" || p == "ne") {
      if (isa<IntType, BoolType, CharType>(t)) {
        rw.replaceOpWithNewOp<LLVM::ICmpOp>(op, p == "eq" ? LLVM::ICmpPredicate::eq : LLVM::ICmpPredicate::ne, x, y);
        return success();
      }
      Value e = lib.equal(rw, l, x, y, t);
      if (p == "ne") e = rw.create<LLVM::XOrOp>(l, e, lib.ctrue(rw, l));
      rw.replaceOp(op, e);
      return success();
    }
    if (isa<StrType>(t)) {
      using P = LLVM::ICmpPredicate;
      P pr = p == "lt" ? P::slt : p == "le" ? P::sle : p == "gt" ? P::sgt : P::sge;
      Value c = lib.call1(rw, l, lib.i(32), "pg.cmp.str", {x, y});
      rw.replaceOpWithNewOp<LLVM::ICmpOp>(op, pr, c, lib.cint(rw, l, 32, 0));
      return success();
    }
    auto it = dyn_cast<IntType>(t);
    if (!it && !isa<CharType>(t)) return failure();
    bool sg = it && it.isSigned();
    LLVM::ICmpPredicate pr = p == "lt" ? (sg ? LLVM::ICmpPredicate::slt : LLVM::ICmpPredicate::ult)
                             : p == "le" ? (sg ? LLVM::ICmpPredicate::sle : LLVM::ICmpPredicate::ule)
                             : p == "gt" ? (sg ? LLVM::ICmpPredicate::sgt : LLVM::ICmpPredicate::ugt)
                                         : (sg ? LLVM::ICmpPredicate::sge : LLVM::ICmpPredicate::uge);
    rw.replaceOpWithNewOp<LLVM::ICmpOp>(op, pr, x, y);
    return success();
  }
};

struct CastLowering : Pat<CastOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(CastOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Value x = a.getOperand();
    Type from = op.getOperand().getType();
    if (isa<FloatType>(op.getType())) {  // exact by the verifier's losslessness rule
      Type F = conv(op.getType());
      auto fi = dyn_cast<IntType>(from);
      if (!F) return failure();
      if (isa<FloatType>(from)) rw.replaceOpWithNewOp<LLVM::FPExtOp>(op, F, x);
      else if (fi && fi.isSigned()) rw.replaceOpWithNewOp<LLVM::SIToFPOp>(op, F, x);
      else if (fi) rw.replaceOpWithNewOp<LLVM::UIToFPOp>(op, F, x);
      else return failure();
      return success();
    }
    if (isa<CharType>(op.getType())) {
      auto fi = dyn_cast<IntType>(from);
      if (!fi || fi.getBits() != 8) return failure();
      rw.replaceOpWithNewOp<LLVM::ZExtOp>(op, lib.i(32), x);
      return success();
    }
    auto to = dyn_cast<IntType>(op.getType());
    if (!to) return failure();
    Type T = lib.i(to.getBits());
    if (isa<CharType>(from)) {
      if (to.getBits() > 32) rw.replaceOpWithNewOp<LLVM::ZExtOp>(op, T, x);
      else if (to.getBits() == 32) rw.replaceOp(op, x);
      else return failure();
      return success();
    }
    if (isa<BoolType>(from)) {
      rw.replaceOpWithNewOp<LLVM::ZExtOp>(op, T, x);
      return success();
    }
    auto fi = dyn_cast<IntType>(from);
    if (!fi) return failure();
    unsigned fw = fi.getBits(), tw = to.getBits();
    if (fw == tw) rw.replaceOp(op, x);
    else if (fw > tw) rw.replaceOpWithNewOp<LLVM::TruncOp>(op, T, x);
    else if (fi.isSigned()) rw.replaceOpWithNewOp<LLVM::SExtOp>(op, T, x);
    else rw.replaceOpWithNewOp<LLVM::ZExtOp>(op, T, x);
    return success();
  }
};

// A conversion between any two number types, defined for every value.
struct ConvLowering : Pat<ConvOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(ConvOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Location l = op.getLoc();
    Value x = a.getOperand();
    Type T = conv(op.getType()), F = x.getType();
    auto fi = dyn_cast<IntType>(op.getOperand().getType()), ti = dyn_cast<IntType>(op.getType());
    if (!T) return failure();
    if (fi && ti) {
      unsigned fw = fi.getBits(), tw = ti.getBits();
      if (fw == tw) rw.replaceOp(op, x);
      else if (fw > tw) rw.replaceOpWithNewOp<LLVM::TruncOp>(op, T, x);
      else if (fi.isSigned()) rw.replaceOpWithNewOp<LLVM::SExtOp>(op, T, x);
      else rw.replaceOpWithNewOp<LLVM::ZExtOp>(op, T, x);
      return success();
    }
    Type f64 = rw.getF64Type();
    if (!fi && !ti) {
      if (F == T) rw.replaceOp(op, x);
      else if (T == f64) rw.replaceOpWithNewOp<LLVM::FPExtOp>(op, T, x);
      else rw.replaceOpWithNewOp<LLVM::FPTruncOp>(op, T, x);
      return success();
    }
    if (fi) {
      if (fi.getBits() < 128) {
        if (fi.isSigned()) rw.replaceOpWithNewOp<LLVM::SIToFPOp>(op, T, x);
        else rw.replaceOpWithNewOp<LLVM::UIToFPOp>(op, T, x);
        return success();
      }
      Value lo = rw.create<LLVM::TruncOp>(l, lib.i(64), x);
      Value hi = rw.create<LLVM::TruncOp>(l, lib.i(64), rw.create<LLVM::LShrOp>(l, x, lib.cint(rw, l, 128, 64)));
      Value d = lib.call1(rw, l, f64, "pg_rt_int128_to_float",
                          {lo, hi, lib.cint(rw, l, 32, fi.isSigned()), lib.cint(rw, l, 32, T == f64 ? 53 : 24)});
      if (T == f64) rw.replaceOp(op, d);
      else rw.replaceOpWithNewOp<LLVM::FPTruncOp>(op, T, d);  // exact, or infinity from 2^128
      return success();
    }
    if (ti.getBits() < 128) {
      std::string nm = std::string(ti.isSigned() ? "llvm.fptosi.sat.i" : "llvm.fptoui.sat.i") + std::to_string(ti.getBits()) +
                       (F == f64 ? ".f64" : ".f32");
      rw.replaceOpWithNewOp<LLVM::CallIntrinsicOp>(op, T, rw.getStringAttr(nm), ValueRange{x});
      return success();
    }
    if (F != f64) x = rw.create<LLVM::FPExtOp>(l, f64, x);
    rw.replaceOp(op, lib.floatToInt128(rw, l, x, ti.isSigned()));
    return success();
  }
};

struct SlotLowering : Pat<SlotOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(SlotOp op, OpAdaptor, ConversionPatternRewriter &rw) const override {
    Type et = lib.mem(cast<SlotType>(op.getType()).getElem());
    if (!et) return failure();
    // Before everything else in the entry block, the call-depth check included:
    // inlining a check splits the block, and LLVM treats an `alloca` outside
    // the entry block as a dynamic one.
    Value slot = lib.entryAlloca(rw, op, et);
    if (!slot) return failure();
    rw.replaceOp(op, slot);
    return success();
  }
};

Type slotElem(Value v) { return cast<SlotType>(v.getType()).getElem(); }
Type pointee(Value v) { return cast<RefType>(v.getType()).getPointee(); }

struct LoadLowering : Pat<pg::LoadOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(pg::LoadOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    auto [p, t] = lib.place(rw, op.getLoc(), a.getSlot(), slotElem(op.getSlot()), op.getPath(), a.getIndices(),
                            op.getIndices().getTypes());
    if (!p) return failure();
    Value v = lib.read(rw, op, p, t);
    if (!v) return failure();
    rw.replaceOp(op, v);
    return success();
  }
};

struct MoveLowering : Pat<MoveOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(MoveOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    auto [p, t] = lib.place(rw, op.getLoc(), a.getSlot(), slotElem(op.getSlot()), op.getPath(), {}, {});
    if (!p) return failure();
    Value v = lib.read(rw, op, p, t);
    if (!v) return failure();
    rw.replaceOp(op, v);
    return success();
  }
};

struct StoreLowering : Pat<pg::StoreOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(pg::StoreOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    auto [p, t] = lib.place(rw, op.getLoc(), a.getSlot(), slotElem(op.getSlot()), op.getPath(), a.getIndices(),
                            op.getIndices().getTypes());
    if (!p) return failure();
    lib.write(rw, op.getLoc(), p, a.getValue(), t);
    rw.eraseOp(op);
    return success();
  }
};

// No type in the native subset has a destructor: ending the owner's scope
// has no observable effect (spec/native.md §3).
struct DropLowering : Pat<DropOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(DropOp op, OpAdaptor, ConversionPatternRewriter &rw) const override {
    rw.eraseOp(op);
    return success();
  }
};

struct BorrowLowering : Pat<BorrowOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(BorrowOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    auto [p, t] = lib.place(rw, op.getLoc(), a.getSlot(), slotElem(op.getSlot()), op.getPath(), a.getIndices(),
                            op.getIndices().getTypes());
    if (!p) return failure();
    rw.replaceOp(op, p);
    return success();
  }
};

struct BorrowRefLowering : Pat<BorrowRefOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(BorrowRefOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    auto [p, t] = lib.place(rw, op.getLoc(), a.getRef(), pointee(op.getRef()), op.getPath(), a.getIndices(),
                            op.getIndices().getTypes());
    if (!p) return failure();
    rw.replaceOp(op, p);
    return success();
  }
};

struct LoadRefLowering : Pat<LoadRefOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(LoadRefOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    auto [p, t] = lib.place(rw, op.getLoc(), a.getRef(), pointee(op.getRef()), op.getPath(), a.getIndices(),
                            op.getIndices().getTypes());
    if (!p) return failure();
    Value v = lib.read(rw, op, p, t);
    if (!v) return failure();
    rw.replaceOp(op, v);
    return success();
  }
};

struct StoreRefLowering : Pat<StoreRefOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(StoreRefOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    auto [p, t] = lib.place(rw, op.getLoc(), a.getRef(), pointee(op.getRef()), op.getPath(), a.getIndices(),
                            op.getIndices().getTypes());
    if (!p) return failure();
    lib.write(rw, op.getLoc(), p, a.getValue(), t);
    rw.eraseOp(op);
    return success();
  }
};

template <typename Op>
struct AggregateLowering : Pat<Op> {
  using Pat<Op>::Pat;
  LogicalResult matchAndRewrite(Op op, typename Op::Adaptor a, ConversionPatternRewriter &rw) const override {
    Type lt = this->conv(op.getType()), t = op.getType();
    if (!lt) return failure();
    if (this->lib.large(t)) {
      Value s = this->lib.entryAlloca(rw, op, this->lib.mem(t));
      if (!s) return failure();
      for (auto [k, v] : llvm::enumerate(a.getOperands()))
        this->lib.write(rw, op.getLoc(), this->lib.address(rw, op.getLoc(), s, t, {static_cast<int64_t>(k)}), v,
                        op->getOperand(k).getType());
      rw.replaceOp(op, s);
      return success();
    }
    rw.replaceOp(op, this->lib.build(rw, op.getLoc(), lt, a.getOperands()));
    return success();
  }
};

// Enums: { tag, payloads... }. In a small value the inactive payloads are
// zero, never undefined.
struct VariantLowering : Pat<VariantOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(VariantOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Value v = lib.variant(rw, op, op.getType(), op.getVariant(), a.getFields(), op.getFields().getTypes());
    if (!v) return failure();
    rw.replaceOp(op, v);
    return success();
  }
};

// A function value: the variant of the function it closes over.
struct ClosureLowering : Pat<ClosureOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(ClosureOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    const EnumDef *d = lib.info().findSum(op.getType());
    if (!d) return failure();
    int64_t k = 0, n = static_cast<int64_t>(d->variants.size());
    while (k < n && d->variants[k].callee != op.getCallee()) ++k;
    if (k == n) return failure();
    Value v = lib.variant(rw, op, op.getType(), k, a.getCaptures(), op.getCaptures().getTypes());
    if (!v) return failure();
    rw.replaceOp(op, v);
    return success();
  }
};

struct CallIndirectLowering : Pat<CallIndirectOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(CallIndirectOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    auto ft = cast<FnType>(op.getCallee().getType());
    Value r = lib.callFn(rw, op, ft.getResult(), lib.callName(ft), a.getOperands());
    if (!r) return failure();
    if (op.getNumResults()) rw.replaceOp(op, r);
    else rw.eraseOp(op);
    return success();
  }
};

struct TagLowering : Pat<TagOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(TagOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    rw.replaceOp(op, lib.part(rw, op.getLoc(), a.getValue(), op.getValue().getType(), {0}, Type()));
    return success();
  }
};

struct VariantFieldLowering : Pat<VariantFieldOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(VariantFieldOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Location l = op.getLoc();
    int64_t variant = op.getVariant();
    Type t = op.getValue().getType();
    Value tag = lib.part(rw, l, a.getValue(), t, {0}, Type());
    Value ok = rw.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, tag, lib.cint(rw, l, 32, variant));
    lib.check(rw, l, ok, "payload of the wrong variant (compiler bug)");
    rw.replaceOp(op, lib.part(rw, l, a.getValue(), t, {variant + 1, static_cast<int64_t>(op.getIndex())}, op.getType()));
    return success();
  }
};

struct RepeatLowering : Pat<RepeatOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(RepeatOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Location l = op.getLoc();
    auto at = cast<ArrayType>(op.getType());
    Type lt = lib.mem(at);
    uint64_t n = op.getCount();
    bool large = lib.large(at);
    if (!lt) return failure();
    if (!large && n <= 64) {
      SmallVector<Value> el(n, a.getValue());
      rw.replaceOp(op, lib.build(rw, l, lt, el));
      return success();
    }
    Value tmp = lib.entryAlloca(rw, op, lt);
    if (!tmp) return failure();
    lib.call(rw, l, lib.fill(rw, l, at), {tmp, a.getValue()});
    if (large) rw.replaceOp(op, tmp);
    else rw.replaceOpWithNewOp<LLVM::LoadOp>(op, lt, tmp);
    return success();
  }
};

struct ExtractLowering : Pat<ExtractOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(ExtractOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    rw.replaceOp(op, lib.part(rw, op.getLoc(), a.getAggregate(), op.getAggregate().getType(),
                              {static_cast<int64_t>(op.getIndex())}, op.getType()));
    return success();
  }
};

struct ExtractIndexLowering : Pat<ExtractIndexOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(ExtractIndexOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Location l = op.getLoc();
    auto at = cast<ArrayType>(op.getArray().getType());
    auto it = dyn_cast<IntType>(op.getIndex().getType());
    Type lt = lib.mem(at), et = conv(at.getElem());
    if (!it || !lt || !et) return failure();
    Value tmp = a.getArray();
    if (!lib.large(at)) {
      tmp = lib.entryAlloca(rw, op, lt);
      if (!tmp) return failure();
      rw.create<LLVM::StoreOp>(l, a.getArray(), tmp);
    }
    Value k = lib.index(rw, l, a.getIndex(), it.getBits(), at.getLen());
    Value p = rw.create<LLVM::GEPOp>(l, lib.ptr(), lt, tmp, ArrayRef<LLVM::GEPArg>{0, k}, true);
    if (lib.large(at.getElem())) rw.replaceOp(op, p);  // part of the array's memory
    else rw.replaceOpWithNewOp<LLVM::LoadOp>(op, et, p);
    return success();
  }
};

struct CallLowering : Pat<CallOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(CallOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    auto it = lib.rets.find(op.getCallee().str());
    if (it == lib.rets.end()) return failure();
    Value r = lib.callFn(rw, op, it->second, op.getCallee(), a.getArgs());
    if (!r) return failure();
    if (op.getNumResults()) rw.replaceOp(op, r);
    else rw.eraseOp(op);
    return success();
  }
};

struct BrLowering : Pat<BrOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(BrOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    rw.replaceOpWithNewOp<LLVM::BrOp>(op, a.getArgs(), op.getDest());
    return success();
  }
};

struct CondBrLowering : Pat<CondBrOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(CondBrOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    rw.replaceOpWithNewOp<LLVM::CondBrOp>(op, a.getCondition(), op.getTrueDest(), a.getTrueArgs(), op.getFalseDest(),
                                          a.getFalseArgs());
    return success();
  }
};

struct SwitchLowering : Pat<SwitchOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(SwitchOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Type vt = op.getValue().getType();
    unsigned w = isa<BoolType>(vt) ? 1 : isa<IntType>(vt) ? cast<IntType>(vt).getBits() : 0;
    if (!w) return failure();
    SmallVector<APInt> cases;
    for (Attribute c : op.getCases()) {
      auto ia = dyn_cast<IntegerAttr>(c);
      if (!ia) return failure();
      cases.push_back(ia.getValue().trunc(w));
    }
    SmallVector<Block *> dests(op.getCaseDests().begin(), op.getCaseDests().end());
    SmallVector<ValueRange> operands(dests.size(), ValueRange{});
    rw.replaceOpWithNewOp<LLVM::SwitchOp>(op, a.getValue(), op.getDefaultDest(), ValueRange{}, cases, dests,
                                          operands);
    return success();
  }
};

struct RetLowering : Pat<RetOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(RetOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Location l = op.getLoc();
    Type t = op.getValue().getType();
    if (lib.large(t)) {
      auto fn = op->getParentOfType<LLVM::LLVMFuncOp>();
      if (!fn) return failure();
      lib.copy(rw, l, fn.getBody().front().getArgument(0), a.getValue(), t);
    }
    if (lib.large(t)) rw.replaceOpWithNewOp<LLVM::ReturnOp>(op, ValueRange{});
    else rw.replaceOpWithNewOp<LLVM::ReturnOp>(op, a.getValue());
    return success();
  }
};

struct TrapLowering : Pat<TrapOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(TrapOp op, OpAdaptor, ConversionPatternRewriter &rw) const override {
    lib.call(rw, op.getLoc(), "pg_rt_trap", {lib.str(rw, op.getLoc(), op.getMessage())});
    rw.replaceOpWithNewOp<LLVM::UnreachableOp>(op);
    return success();
  }
};

struct UnreachableLowering : Pat<UnreachableOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(UnreachableOp op, OpAdaptor, ConversionPatternRewriter &rw) const override {
    lib.call(rw, op.getLoc(), "pg_rt_trap", {lib.str(rw, op.getLoc(), "reached unreachable code (compiler bug)")});
    rw.replaceOpWithNewOp<LLVM::UnreachableOp>(op);
    return success();
  }
};

//===----------------------------------------------------------------------===//
// 5. The C entry point and result printing (interp::show)
//===----------------------------------------------------------------------===//

void print(Lib &lib, OpBuilder &b, Location l, Value v, Type t);

// `print`: a `str` or `char` as it is, anything else as in a result; then a
// line break.
struct PrintLowering : Pat<PrintOp> {
  using Pat::Pat;
  LogicalResult matchAndRewrite(PrintOp op, OpAdaptor a, ConversionPatternRewriter &rw) const override {
    Location l = op.getLoc();
    Value v = a.getOperand();
    Type t = op.getOperand().getType();
    if (isa<StrType>(t)) {
      Value p = rw.create<LLVM::ExtractValueOp>(l, v, ArrayRef<int64_t>{0});
      Value n = rw.create<LLVM::ExtractValueOp>(l, v, ArrayRef<int64_t>{1});
      lib.call(rw, l, "pg_rt_write_str", {p, n});
    } else if (isa<CharType>(t)) {
      lib.call(rw, l, "pg_rt_write_char", {v});
    } else {
      print(lib, rw, l, v, t);
    }
    lib.call(rw, l, "pg_rt_end_line", {});
    rw.eraseOp(op);
    return success();
  }
};

// pg.show.<sum>(v): `<fn name>` for a function value; for an enum, `Name` or `Name(field, ...)` for the value's variant.
void showSum(Lib &lib, OpBuilder &b, Location l, Type t) {
  if (!lib.defineOnce(lib.showName(t))) return;
  const EnumDef &ed = lib.info().sum(t);
  Type T = lib.conv(t);
  auto f = lib.internal(b, l, lib.showName(t), lib.voidTy(), {T});
  OpBuilder::InsertionGuard g(b);
  Block *entry = b.createBlock(&f.getBody(), {}, {T}, {l});
  Value v = entry->getArgument(0);
  auto s = [&](StringRef text) { lib.call(b, l, "pg_rt_print_str", {lib.str(b, l, text)}); };
  SmallVector<APInt> keys;
  SmallVector<Block *> dests;
  for (auto [k, var] : llvm::enumerate(ed.variants)) {
    keys.push_back(APInt(32, k));
    dests.push_back(b.createBlock(&f.getBody(), f.getBody().end()));
    if (isa<FnType>(t)) {
      s("<fn " + var.name + ">");
      b.create<LLVM::ReturnOp>(l, ValueRange{});
      continue;
    }
    s(var.name + (var.fields.empty() ? "" : "("));
    for (auto [j, e] : llvm::enumerate(var.fields)) {
      if (j) s(", ");
      print(lib, b, l, lib.part(b, l, v, t, {static_cast<int64_t>(k) + 1, static_cast<int64_t>(j)}, e), e);
    }
    if (!var.fields.empty()) s(")");
    b.create<LLVM::ReturnOp>(l, ValueRange{});
  }
  Block *bad = b.createBlock(&f.getBody(), f.getBody().end());
  lib.call(b, l, "pg_rt_trap", {lib.str(b, l, "reached unreachable code (compiler bug)")});
  b.create<LLVM::UnreachableOp>(l);
  b.setInsertionPointToEnd(entry);
  Value tag = lib.part(b, l, v, t, {0}, Type());
  SmallVector<ValueRange> none(dests.size(), ValueRange{});
  b.create<LLVM::SwitchOp>(l, tag, bad, ValueRange{}, keys, dests, none);
}

// pg.show.m<k>(ptr): prints a large array, element by element in a loop.
void showArray(Lib &lib, OpBuilder &b, Location l, ArrayType t) {
  std::string nm = lib.nameMem("show", t);
  if (!lib.defineOnce(nm)) return;
  Type e = t.getElem();
  auto f = lib.internal(b, l, nm, lib.voidTy(), {lib.ptr()});
  OpBuilder::InsertionGuard g(b);
  Region &body = f.getBody();
  auto put = [&](Value s) { lib.call(b, l, "pg_rt_print_str", {s}); };
  Block *entry = b.createBlock(&body, {}, {lib.ptr()}, {l});
  Block *head = b.createBlock(&body, body.end(), {lib.i(64)}, {l});
  Block *one = b.createBlock(&body, body.end()), *done = b.createBlock(&body, body.end());
  put(lib.str(b, l, "]"));
  b.create<LLVM::ReturnOp>(l, ValueRange{});
  b.setInsertionPointToEnd(entry);
  put(lib.str(b, l, "["));
  b.create<LLVM::BrOp>(l, ValueRange{lib.cint(b, l, 64, 0)}, head);
  b.setInsertionPointToEnd(head);
  Value k = head->getArgument(0);
  Value more = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::ult, k, lib.cint(b, l, 64, t.getLen()));
  b.create<LLVM::CondBrOp>(l, more, one, done);
  b.setInsertionPointToEnd(one);
  Value first = b.create<LLVM::ICmpOp>(l, LLVM::ICmpPredicate::eq, k, lib.cint(b, l, 64, 0));
  put(b.create<LLVM::SelectOp>(l, first, lib.str(b, l, ""), lib.str(b, l, ", ")));
  Value p = b.create<LLVM::GEPOp>(l, lib.ptr(), lib.mem(t), entry->getArgument(0), ArrayRef<LLVM::GEPArg>{0, k}, true);
  print(lib, b, l, lib.large(e) ? p : b.create<LLVM::LoadOp>(l, lib.conv(e), p).getResult(), e);
  b.create<LLVM::BrOp>(l, ValueRange{b.create<LLVM::AddOp>(l, k, lib.cint(b, l, 64, 1)).getResult()}, head);
}

void print(Lib &lib, OpBuilder &b, Location l, Value v, Type t) {
  auto s = [&](StringRef text) { lib.call(b, l, "pg_rt_print_str", {lib.str(b, l, text)}); };
  if (auto it = dyn_cast<IntType>(t)) {
    auto [lo, hi] = lib.halves(b, l, v, it.getBits(), it.isSigned());
    lib.call(b, l, "pg_rt_print_int", {lo, hi, lib.cint(b, l, 32, it.isSigned() ? 1 : 0)});
    return;
  }
  if (isa<BoolType>(t)) {
    Value p = b.create<LLVM::SelectOp>(l, v, lib.str(b, l, "true"), lib.str(b, l, "false"));
    lib.call(b, l, "pg_rt_print_str", {p});
    return;
  }
  if (auto ft = dyn_cast<FloatType>(t)) {
    bool f32 = ft.getKind() == kF32;
    Value d = f32 ? b.create<LLVM::FPExtOp>(l, Float64Type::get(b.getContext()), v).getResult() : v;
    lib.call(b, l, "pg_rt_print_float", {d, lib.cint(b, l, 32, f32 ? 1 : 0)});
    return;
  }
  if (isa<CharType>(t)) return lib.call(b, l, "pg_rt_print_char", {v});
  if (isa<StrType>(t)) {
    Value p = b.create<LLVM::ExtractValueOp>(l, v, ArrayRef<int64_t>{0});
    Value n = b.create<LLVM::ExtractValueOp>(l, v, ArrayRef<int64_t>{1});
    return lib.call(b, l, "pg_rt_print_text", {p, n});
  }
  if (auto at = dyn_cast<ArrayType>(t); at && lib.large(t)) {
    showArray(lib, b, l, at);
    lib.call(b, l, lib.memName("show", t), {v});
    return;
  }
  if (Info::isSum(t)) {
    showSum(lib, b, l, t);
    lib.call(b, l, lib.showName(t), {v});
    return;
  }
  std::vector<Type> fs;
  auto st = dyn_cast<StructType>(t);
  if (auto at = dyn_cast<ArrayType>(t)) fs.assign(at.getLen(), at.getElem());
  else fs = lib.info().fields(t);
  const StructDef *sd = st ? &lib.info().structDef(st.getId()) : nullptr;
  if (sd) s(sd->name + " { ");
  else s(isa<TupleType>(t) ? "(" : "[");
  for (size_t k = 0; k < fs.size(); ++k) {
    if (k) s(", ");
    if (sd) s(sd->fieldNames[k] + ": ");
    print(lib, b, l, lib.part(b, l, v, t, {static_cast<int64_t>(k)}, fs[k]), fs[k]);
  }
  s(sd ? " }" : isa<TupleType>(t) ? ")" : "]");
}

// Large block parameters go through slots: every edge stores its arguments,
// and the target loads copies. A pointer passed along the edge instead could
// name storage that the next iteration of a loop writes again.
void largeBlockParams(OpBuilder &b, func::FuncOp f, const Info &info) {
  OpBuilder::InsertionGuard g(b);
  Location l = f.getLoc();
  SmallVector<Block *> blocks;
  for (Block &block : llvm::drop_begin(f.getBody()))
    if (llvm::any_of(block.getArgumentTypes(), [&](Type t) { return info.large(t); })) blocks.push_back(&block);
  for (Block *block : blocks) {
    // One block per edge: both sides of a conditional branch may come here,
    // with different arguments.
    SmallVector<std::pair<Operation *, unsigned>> edges;
    for (auto it = block->pred_begin(), e = block->pred_end(); it != e; ++it)
      edges.push_back({(*it)->getTerminator(), it.getSuccessorIndex()});
    SmallVector<BrOp> branches;
    for (auto [term, k] : edges) {
      if (auto br = dyn_cast<BrOp>(term)) {
        branches.push_back(br);
        continue;
      }
      SuccessorOperands ops = cast<BranchOpInterface>(term).getSuccessorOperands(k);
      SmallVector<Value> args(ops.getForwardedOperands());
      ops.erase(0, ops.size());
      Block *edge = b.createBlock(block);
      branches.push_back(b.create<BrOp>(l, args, block));
      term->setSuccessor(edge, k);
    }
    for (unsigned k = block->getNumArguments(); k-- > 0;) {
      BlockArgument arg = block->getArgument(k);
      Type t = arg.getType();
      if (!info.large(t)) continue;
      b.setInsertionPointToStart(&f.getBody().front());
      Value slot = b.create<SlotOp>(l, SlotType::get(b.getContext(), t), b.getStringAttr(""));
      for (BrOp br : branches) {
        b.setInsertionPoint(br);
        b.create<pg::StoreOp>(l, slot, br.getArgs()[k], ValueRange{}, ArrayRef<int64_t>{});
        br.getArgsMutable().erase(k);
      }
      b.setInsertionPointToStart(block);
      arg.replaceAllUsesWith(b.create<pg::LoadOp>(l, t, slot, ValueRange{}, ArrayRef<int64_t>{}).getResult());
      block->eraseArgument(k);
    }
  }
}

}  // namespace

LowerResult lowerToLLVM(ModuleOp mod) {
  MLIRContext *ctx = mod.getContext();
  registerLoweringDialects(*ctx);
  Location l = mod.getLoc();
  auto entryAttr = mod->getAttrOfType<FlatSymbolRefAttr>("pg.entry");
  if (!entryAttr) return {LowerStatus::NoEntry, "the module has no entry function"};
  auto entry = mod.lookupSymbol<func::FuncOp>(entryAttr.getValue());
  if (!entry) return {LowerStatus::Inconsistent, "pg.entry names no function"};
  if (entry.getFunctionType().getNumResults() != 1)
    return {LowerStatus::Inconsistent, "the entry function has no result type"};
  Type entryResult = entry.getFunctionType().getResult(0);
  std::string entryName = entry.getSymName().str();

  std::optional<Info> info;
  try {
    info.emplace(mod);
    Analysis an(mod, *info);
    std::vector<func::FuncOp> order = an.reach(entry);
    info->collectFunctions(mod, order);
    for (func::FuncOp f : order) an.func(f);
    if (!isUnit(entryResult)) an.printable(entryResult);
    // Only what the entry needs is lowered (spec/native.md §2).
    std::set<Operation *> keep(order.begin(), order.end());
    SmallVector<Operation *> drop;
    for (Operation &op : *mod.getBody())
      if (isa<func::FuncOp>(op) && !keep.count(&op)) drop.push_back(&op);
    for (Operation *op : drop) op->erase();
  } catch (const Unsupported &e) {
    return {LowerStatus::Unsupported, e.what()};
  } catch (const Inconsistent &e) {
    return {LowerStatus::Inconsistent, std::string("PIR inconsistent with its verification: ") + e.what()};
  }

  OperandConverter tc(ctx, *info);
  PgTypeConverter memory(ctx, *info);
  Lib lib(mod, *info, tc, memory);
  OpBuilder b(ctx);
  b.setInsertionPointToEnd(mod.getBody());
  lib.declareRuntime(b, l);
  // Results of every function (calls name their callee's result type), and
  // the helpers the bodies need.
  for (auto f : mod.getOps<func::FuncOp>()) {
    Type r = f.getFunctionType().getResult(0);
    if (!tc.convertType(r)) return {LowerStatus::Failed, "cannot convert the result type of " + f.getSymName().str()};
    lib.rets[f.getSymName().str()] = r;
    for (Block &blk : f.getBody())
      for (Operation &op : blk) {
        if (auto bo = dyn_cast<BinOp>(op)) {
          auto it = dyn_cast<IntType>(bo.getLhs().getType());
          if (it && bo.getKind() == "pow") lib.pow(b, l, it, cast<IntType>(bo.getRhs().getType()));
          if (it && it.getBits() == 128 && (bo.getKind() == "div" || bo.getKind() == "rem"))
            lib.div128(b, l, it.isSigned() ? (bo.getKind() == "div" ? "sdiv" : "srem")
                                           : (bo.getKind() == "div" ? "udiv" : "urem"));
        }
        if (auto co = dyn_cast<pg::CmpOp>(op); co && (co.getPred() == "eq" || co.getPred() == "ne"))
          lib.enumEq(b, l, co.getLhs().getType());
        if (auto ci = dyn_cast<CallIndirectOp>(op)) lib.fnCall(b, l, cast<FnType>(ci.getCallee().getType()));
        if (auto ro = dyn_cast<RepeatOp>(op); ro && (ro.getCount() > 64 || info->large(ro.getType())))
          lib.fill(b, l, cast<ArrayType>(ro.getType()));
      }
  }

  {
    std::map<std::string, size_t> index;
    for (auto f : mod.getOps<func::FuncOp>()) index.emplace(f.getSymName().str(), index.size());
    std::vector<std::vector<size_t>> calls(index.size());
    for (auto f : mod.getOps<func::FuncOp>()) {
      auto &callees = calls[index[f.getSymName().str()]];
      for (Block &blk : f.getBody())
        for (Operation &op : blk) {
          if (auto c = dyn_cast<CallOp>(op)) callees.push_back(index.at(c.getCallee().str()));
          if (auto c = dyn_cast<CallIndirectOp>(op))
            for (const VariantDef &v : info->sum(c.getCallee().getType()).variants) callees.push_back(index.at(v.callee));
        }
    }
    std::vector<bool> check = native::must_check_depth(calls, index.at(entryName));
    for (auto &[name, k] : index)
      if (check[k]) lib.checksDepth.insert(name);
  }

  // Blocks no path reaches (the frontend leaves e.g. the failure arm of an
  // irrefutable pattern) can never run; the conversion driver visits only
  // reachable blocks, so they are erased first. They were still checked
  // above, so the native subset is decided exactly as by the direct emitter.
  {
    IRRewriter rw(ctx);
    for (auto f : mod.getOps<func::FuncOp>()) {
      (void)eraseUnreachableBlocks(rw, f.getBody());
      largeBlockParams(rw, f, *info);
    }
  }

  ConversionTarget target(*ctx);
  target.addLegalDialect<LLVM::LLVMDialect>();
  target.addLegalOp<ModuleOp>();
  target.addIllegalDialect<PgDialect, func::FuncDialect>();
  RewritePatternSet patterns(ctx);
  patterns.add<FuncLowering, ConstLowering, BinLowering, UnLowering, CmpLowering, CastLowering, ConvLowering, PrintLowering, SlotLowering,
               LoadLowering, MoveLowering, StoreLowering, DropLowering, BorrowLowering, BorrowRefLowering,
               LoadRefLowering, StoreRefLowering, AggregateLowering<TupleOp>, AggregateLowering<StructOp>,
               AggregateLowering<ArrayOp>, VariantLowering, ClosureLowering, CallIndirectLowering, TagLowering, VariantFieldLowering, RepeatLowering, ExtractLowering, ExtractIndexLowering, CallLowering,
               BrLowering, CondBrLowering, SwitchLowering, RetLowering, TrapLowering, UnreachableLowering>(tc, ctx,
                                                                                                          lib);
  if (failed(applyFullConversion(mod, target, std::move(patterns))))
    return {LowerStatus::Failed, "the pg -> LLVM conversion failed"};

  // pg.program: call the entry, print its result; main: run it on the
  // runtime's large-stack thread, so the depth limit decides overflow.
  b.setInsertionPointToEnd(mod.getBody());
  auto prog = lib.internal(b, l, "pg.program", lib.voidTy(), {});
  b.createBlock(&prog.getBody());
  Value r;
  if (info->large(entryResult)) {
    r = b.create<LLVM::AllocaOp>(l, lib.ptr(), lib.mem(entryResult), lib.cint(b, l, 64, 1), 0);
    lib.call(b, l, entryName, {r, lib.cint(b, l, 64, 1)});
  } else {
    r = lib.call1(b, l, lib.conv(entryResult), entryName, {lib.cint(b, l, 64, 1)});
  }
  if (!isUnit(entryResult)) {
    print(lib, b, l, r, entryResult);
    lib.call(b, l, "pg_rt_print_str", {lib.str(b, l, "\n")});
  }
  b.create<LLVM::ReturnOp>(l, ValueRange{});
  b.setInsertionPointToEnd(mod.getBody());
  auto mainFn = b.create<LLVM::LLVMFuncOp>(l, "main", LLVM::LLVMFunctionType::get(lib.i(32), {}),
                                           LLVM::Linkage::External);
  b.createBlock(&mainFn.getBody());
  lib.call(b, l, "pg_rt_run", {b.create<LLVM::AddressOfOp>(l, prog).getResult()});
  b.create<LLVM::ReturnOp>(l, lib.cint(b, l, 32, 0));

  // The pg module attributes have been consumed.
  for (StringRef a : {"pg.pirb_minor", "pg.structs", "pg.enums", "pg.entry"}) mod->removeAttr(a);
  return {};
}

bool translateToLLVMIR(ModuleOp mod, std::string &ir, std::string &error) {
  MLIRContext &ctx = *mod.getContext();
  registerBuiltinDialectTranslation(ctx);
  registerLLVMDialectTranslation(ctx);
  // LLVM IR cannot branch twice to one block with different arguments.
  LLVM::ensureDistinctSuccessors(mod);
  llvm::LLVMContext llctx;
  std::unique_ptr<llvm::Module> lm = translateModuleToLLVMIR(mod, llctx, "pegasus");
  if (!lm) {
    error = "translation of the LLVM dialect to LLVM IR failed";
    return false;
  }
  llvm::raw_string_ostream os(ir);
  lm->print(os, nullptr);
  os.flush();
  return true;
}

}  // namespace pegasus::pg
