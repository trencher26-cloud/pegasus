// PIR -> textual LLVM IR (spec/native.md). The emitted code reproduces the
// reference interpreter's observable behaviour for the native subset:
// integer semantics with trap / wrap / saturate modes, materialized traps
// with the interpreter's messages, places and references, and the result
// printed in the interpreter's format.
#include "emit_llvm.hpp"

#include "call_depth.hpp"
#include "large.hpp"

#include <cstring>
#include <map>
#include <set>
#include <sstream>
#include <vector>

namespace pegasus::native {
using namespace pir;

namespace {

// ---- 128-bit helpers (portable: two 64-bit halves)

U128 sext(U128 v, unsigned w) {
  if (w >= 128) return v;
  if (w == 64) return {v.lo, (v.lo >> 63) ? ~0ull : 0};
  u64 m = (1ull << w) - 1;
  u64 lo = v.lo & m;
  bool neg = (lo >> (w - 1)) & 1;
  return {neg ? (lo | ~m) : lo, neg ? ~0ull : 0};
}

// Decimal text of an unsigned 128-bit value.
std::string udec(U128 v) {
  if (v.lo == 0 && v.hi == 0) return "0";
  std::string s;
  while (v.lo || v.hi) {
    // Divide by 10 using 32-bit limbs.
    std::uint32_t limb[4] = {std::uint32_t(v.hi >> 32), std::uint32_t(v.hi), std::uint32_t(v.lo >> 32),
                             std::uint32_t(v.lo)};
    u64 rem = 0;
    for (auto &l : limb) {
      u64 cur = (rem << 32) | l;
      l = std::uint32_t(cur / 10);
      rem = cur % 10;
    }
    v.hi = (u64(limb[0]) << 32) | limb[1];
    v.lo = (u64(limb[2]) << 32) | limb[3];
    s.push_back(char('0' + rem));
  }
  return std::string(s.rbegin(), s.rend());
}

// LLVM literal for a bit pattern in an integer of width w: the signed value.
std::string lit(U128 v, unsigned w) {
  U128 s = sext(v, w);
  if (s.hi >> 63) {
    U128 neg{~s.lo + 1, ~s.hi + (s.lo == 0 ? 1 : 0)};
    return "-" + udec(neg);
  }
  return udec(s);
}

std::string escape_bytes(const std::string &s) {
  static const char *hex = "0123456789ABCDEF";
  std::string o;
  for (unsigned char c : s) {
    if (c >= 0x20 && c < 0x7f && c != '"' && c != '\\') {
      o.push_back(char(c));
    } else {
      o.push_back('\\');
      o.push_back(hex[c >> 4]);
      o.push_back(hex[c & 15]);
    }
  }
  return o;
}

const char *verb(BinOp op) {
  switch (op) {
  case BinOp::Add: return "add";
  case BinOp::Sub: return "subtract";
  case BinOp::Mul: return "multiply";
  case BinOp::Div: return "divide";
  default: return "calculate the remainder";
  }
}

class Emitter {
public:
  explicit Emitter(const Module &m) : m_(m) {}

  std::string run() {
    if (!m_.has_entry) throw Unsupported("the module has no entry function");
    reach(m_.entry);
    collect_functions();
    collect_calls();
    std::string funcs;
    for (u32 f : order_) funcs += func(f);
    std::string wrapper = main_wrapper();
    std::ostringstream o;
    o << "; Pegasus native backend: PIRB " << 1 << "." << m_.minor << " -> LLVM IR (llvmorg-18.1.3)\n";
    o << "; ModuleID = 'pegasus'\n\n";
    o << "declare void @pg_rt_trap(ptr) cold noreturn nounwind\n";
    o << "declare void @pg_rt_trap_shift(i64, i64, ptr, i32) cold noreturn nounwind\n";
    o << "declare void @pg_rt_trap_index(i64, i64, i64) cold noreturn nounwind\n";
    o << "declare void @pg_rt_write_str(ptr, i64) nounwind\n";
    o << "declare void @pg_rt_write_char(i32) nounwind\n";
    o << "declare void @pg_rt_end_line()\n";
    o << "declare void @pg_rt_print_int(i64, i64, i32) nounwind\n";
    o << "declare void @pg_rt_print_str(ptr) nounwind\n";
    o << "declare void @pg_rt_print_float(double, i32) nounwind\n";
    o << "declare void @pg_rt_print_char(i32) nounwind\n";
    o << "declare void @pg_rt_print_text(ptr, i64) nounwind\n";
    o << "declare double @pg_rt_pow(double, double) nounwind\n";
    o << "declare double @pg_rt_powi(double, i32) nounwind\n";
    o << "declare float @pg_rt_powif(float, i32) nounwind\n";
    o << "declare void @pg_rt_run(ptr) nounwind\n";
    for (auto &d : decls_) o << d << "\n";
    o << "\n" << globals_ << "\n" << helpers_ << funcs << wrapper;
    return o.str();
  }

private:
  const Module &m_;
  std::vector<u32> order_;
  std::set<u32> seen_;
  std::set<std::string> decls_;
  std::map<std::string, std::string> strs_;
  std::string globals_, helpers_;
  std::set<std::string> helper_names_;

  // ---- reachability (only what the entry needs is translated)
  void reach(u32 entry) {
    std::vector<u32> work{entry};
    while (!work.empty()) {
      u32 f = work.back();
      work.pop_back();
      if (!seen_.insert(f).second) continue;
      order_.push_back(f);
      const Func &fn = m_.funcs.at(f);
      if (!fn.defined) throw Unsupported("call of extern function `" + fn.name + "`");
      for (auto &b : fn.blocks)
        for (auto &i : b.insts)
          if (i.op == Op::Call || i.op == Op::Closure) work.push_back(i.a);
    }
  }

  // ---- sums: enums and function values
  //
  // A function value is defunctionalized (spec/native.md §3): the program is
  // closed, so a value of type `fn(A) -> R` can only come from one of the
  // `closure` instructions of that type, and it is a sum with one variant per
  // closed-over function, holding the captured values. No heap is involved.

  struct Variant {
    std::string name;
    std::vector<TypeP> fields;  // enum payload, or captured values
    u32 func = 0;               // function values: the function called
  };
  struct Sum {
    std::string id;  // for helper names: `enum3`, `fn0`
    std::vector<Variant> variants;
  };
  std::map<u32, Sum> enum_sums_;
  std::map<std::string, Sum> fn_sums_;  // by type_key

  // Structural identity of a type.
  static std::string type_key(const TypeP &t) {
    std::string s = std::to_string(static_cast<int>(t->kind));
    switch (t->kind) {
    case Type::Int: return s + "." + std::to_string(static_cast<int>(t->ity));
    case Type::Float: return s + "." + std::to_string(static_cast<int>(t->fty));
    case Type::Struct: case Type::Enum: return s + "." + std::to_string(t->id);
    case Type::Array: return s + "[" + std::to_string(t->len) + "]" + type_key(t->inner);
    case Type::Ptr: case Type::Ref: return s + (t->mut_ ? "m" : "c") + type_key(t->inner);
    case Type::Tuple: case Type::Fn: {
      s += "(";
      for (auto &e : t->elems) s += type_key(e) + ",";
      return s + ")" + (t->kind == Type::Fn ? type_key(t->inner) : "");
    }
    default: return s;
    }
  }

  // The `closure` instructions of every reachable function, by type.
  void collect_functions() {
    for (u32 f : order_)
      for (auto &b : m_.funcs[f].blocks)
        for (auto &i : b.insts) {
          if (i.op != Op::Closure) continue;
          if (!i.has_result) inconsistent("instruction without a result");
          const TypeP &t = m_.funcs[f].values.at(i.result);
          const Func &g = m_.funcs[i.a];
          if (t->kind != Type::Fn || g.params.size() != i.args.size() + t->elems.size()) inconsistent("closure type");
          Sum &sum = fn_sum(t);
          bool known = false;
          for (auto &v : sum.variants) known |= v.func == i.a;
          if (known) continue;
          sum.variants.push_back(
              {g.name, std::vector<TypeP>(g.params.begin(), g.params.begin() + std::ptrdiff_t(i.args.size())), i.a});
        }
  }
  // Which functions compare their depth with the limit (call_depth.hpp).
  std::set<u32> checks_depth_;
  void collect_calls() {
    std::map<u32, std::size_t> index;
    for (u32 f : order_) index.emplace(f, index.size());
    std::vector<std::vector<std::size_t>> calls(order_.size());
    for (u32 f : order_)
      for (auto &b : m_.funcs[f].blocks)
        for (auto &i : b.insts) {
          if (i.op == Op::Call) calls[index.at(f)].push_back(index.at(i.a));
          if (i.op == Op::CallIndirect)
            for (auto &v : fn_sum(m_.funcs[f].values.at(i.a)).variants) calls[index.at(f)].push_back(index.at(v.func));
        }
    auto check = must_check_depth(calls, index.at(m_.entry));
    for (auto [f, k] : index)
      if (check[k]) checks_depth_.insert(f);
  }
  Sum &fn_sum(const TypeP &t) {
    auto [it, fresh_one] = fn_sums_.try_emplace(type_key(t));
    if (fresh_one) it->second.id = "fn" + std::to_string(fn_sums_.size() - 1);
    return it->second;
  }
  const Sum &sum_of(const TypeP &t) {
    if (t->kind == Type::Fn) return fn_sum(t);
    if (t->kind != Type::Enum) inconsistent("expected an enum");
    auto [it, fresh_one] = enum_sums_.try_emplace(t->id);
    if (fresh_one) {
      it->second.id = "enum" + std::to_string(t->id);
      for (auto &v : m_.enums[t->id].variants) it->second.variants.push_back({v.first, v.second, 0});
    }
    return it->second;
  }
  std::set<std::string> open_;  // function types whose layout is being computed

  // The emitter relies on the verifier's typing; a file that claims to be
  // verified but is not (corruption the checksum missed, or a forged
  // file) must fail closed rather than crash.
  [[noreturn]] static void inconsistent(const std::string &what) {
    throw FormatError("PIR inconsistent with its verification: " + what);
  }
  static const TypeP &array(const TypeP &t) {
    if (t->kind != Type::Array) inconsistent("expected an array");
    return t;
  }

  // ---- names, types, strings
  std::string fname(u32 f) const {
    return "@\"pg." + std::to_string(f) + "." + escape_bytes(m_.funcs[f].name) + "\"";
  }

  std::string ty(const TypeP &t, int depth = 0) {
    if (depth > 64) throw Unsupported("type nesting too deep");
    switch (t->kind) {
    case Type::Int: return "i" + std::to_string(bits(t->ity));
    case Type::Bool: return "i1";
    case Type::Tuple: {
      std::string s = "{";
      for (std::size_t i = 0; i < t->elems.size(); ++i) s += (i ? ", " : " ") + ty(t->elems[i], depth + 1);
      return s + (t->elems.empty() ? "}" : " }");
    }
    case Type::Struct: {
      auto &sd = m_.structs[t->id];
      std::string s = "{";
      for (std::size_t i = 0; i < sd.fields.size(); ++i)
        s += (i ? ", " : " ") + ty(sd.fields[i].second, depth + 1);
      return s + (sd.fields.empty() ? "}" : " }");
    }
    case Type::Array: return "[" + std::to_string(t->len) + " x " + ty(t->inner, depth + 1) + "]";
    case Type::Ref: ty(t->inner, depth + 1); return "ptr";
    case Type::Float:
      if (t->fty == FloatTy::F64) return "double";
      if (t->fty == FloatTy::F32) return "float";
      throw Unsupported("`f16` and `bf16`");
    case Type::Char: return "i32";  // a Unicode scalar value
    case Type::Str: return "{ ptr, i64 }";  // bytes and length
    case Type::Enum: case Type::Fn: {
      std::string key;
      if (t->kind == Type::Fn) {
        key = type_key(t);
        // Such a value would contain itself.
        if (!open_.insert(key).second)
          throw Unsupported("closures that capture function values of their own type");
      }
      // { tag, payload of variant 0, payload of variant 1, ... }
      // (spec/native.md §3): each payload is a struct of the variant's fields.
      std::string s = "{ i32";
      for (std::size_t k = 0; k < sum_of(t).variants.size(); ++k) s += ", " + payload_ty(t, k, depth + 1);
      if (!key.empty()) open_.erase(key);
      return s + " }";
    }
    case Type::Ptr: throw Unsupported("raw pointers");
    case Type::Region: throw Unsupported("regions");
    }
    throw Unsupported("type");
  }

  std::string payload_ty(const TypeP &t, std::size_t variant, int depth = 0) {
    std::string s = "{";
    auto &fs = payload(t, variant);
    for (std::size_t i = 0; i < fs.size(); ++i) s += (i ? ", " : " ") + ty(fs[i], depth + 1);
    return s + (fs.empty() ? "}" : " }");
  }
  const std::vector<TypeP> &payload(const TypeP &t, std::size_t variant) {
    auto &vs = sum_of(t).variants;
    if (variant >= vs.size()) inconsistent("variant out of range");
    return vs[variant].fields;
  }

  // ---- large values (large.hpp): operands that are pointers

  std::map<std::string, bool> large_;
  std::uint64_t leaves(const TypeP &t) {
    std::uint64_t n = 0;
    switch (t->kind) {
    case Type::Str: return 2;
    case Type::Tuple: case Type::Struct:
      for (auto &f : fields(t)) n = leaves_add(n, leaves(f));
      return n;
    case Type::Array: return leaves_add(0, leaves(t->inner), t->len);
    case Type::Enum: case Type::Fn:
      n = 1;
      for (auto &v : sum_of(t).variants)
        for (auto &f : v.fields) n = leaves_add(n, leaves(f));
      return n;
    default: return 1;
    }
  }
  bool large(const TypeP &t) {
    switch (t->kind) {
    case Type::Tuple: case Type::Struct: case Type::Array: case Type::Enum: case Type::Fn: break;
    default: return false;
    }
    auto key = type_key(t);
    auto it = large_.find(key);
    if (it != large_.end()) return it->second;
    ty(t);  // refuses types whose size has no bound
    return large_[key] = leaves(t) > large_leaves();
  }
  // The type of an operand, argument or result.
  std::string aty(const TypeP &t) { return large(t) ? "ptr" : ty(t); }

  void copy(const std::string &to, const std::string &from, const TypeP &t) { emit(copy_text(to, from, t)); }
  std::string copy_text(const std::string &to, const std::string &from, const TypeP &t) {
    decls_.insert("declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)");
    return "call void @llvm.memcpy.p0.p0.i64(ptr " + to + ", ptr " + from + ", i64 ptrtoint (ptr getelementptr (" +
           ty(t) + ", ptr null, i64 1) to i64), i1 false)";
  }
  // Read a value of type t at address p into `r`, a value's storage if large.
  void read(const std::string &r, const std::string &p, const TypeP &t) {
    if (large(t)) copy(r, p, t);
    else emit(r + " = load " + ty(t) + ", ptr " + p);
  }
  void write(const std::string &p, const std::string &v, const TypeP &t) {
    if (large(t)) copy(p, v, t);
    else emit("store " + ty(t) + " " + v + ", ptr " + p);
  }
  std::string address(const std::string &v, const TypeP &t, const std::string &at) {
    auto p = fresh();
    emit(p + " = getelementptr inbounds " + ty(t) + ", ptr " + v + ", i32 0, i32 " + at);
    return p;
  }
  // The part of the value v (of type t) at the constant indexes `at`, itself
  // of type pt (null: a tag), named r. A large part of a large value is that
  // value's memory: storage is never written again while the value is live,
  // and the whole is live wherever the part is.
  std::string part(const std::string &v, const TypeP &t, const std::vector<std::size_t> &at, const TypeP &pt,
                   std::string r = "") {
    if (r.empty()) r = fresh();
    std::string idx;
    for (auto k : at) idx += (idx.empty() ? "" : ", ") + std::string(large(t) ? "i32 " : "") + std::to_string(k);
    if (!large(t)) {
      emit(r + " = extractvalue " + ty(t) + " " + v + ", " + idx);
      return r;
    }
    bool alias = pt && large(pt);
    auto p = alias ? r : fresh();
    emit(p + " = getelementptr inbounds " + ty(t) + ", ptr " + v + ", i32 0, " + idx);
    if (!alias) emit(r + " = load " + (pt ? ty(pt) : std::string("i32")) + ", ptr " + p);
    return r;
  }
  // Instructions whose large result is part of an operand, not new storage.
  static bool aliases(Op op) { return op == Op::Extract || op == Op::ExtractIndex || op == Op::VariantField; }

  // Field types of a tuple or struct.
  std::vector<TypeP> fields(const TypeP &t) const {
    if (t->kind == Type::Tuple) return t->elems;
    std::vector<TypeP> v;
    for (auto &f : m_.structs[t->id].fields) v.push_back(f.second);
    return v;
  }

  std::string str(const std::string &s) {
    auto it = strs_.find(s);
    if (it != strs_.end()) return it->second;
    std::string g = "@.s." + std::to_string(strs_.size());
    globals_ += g + " = private unnamed_addr constant [" + std::to_string(s.size() + 1) + " x i8] c\"" +
                escape_bytes(s) + "\\00\"\n";
    strs_[s] = g;
    return g;
  }

  // ---- per-function state
  struct Fx {
    const Func *f = nullptr;
    std::vector<std::string> op;  // operand text of every value
    std::string allocas;
    std::string cur;  // current block body
    int label = 0, tmp = 0;
  };
  Fx *x_ = nullptr;

  std::string fresh() { return "%t" + std::to_string(x_->tmp++); }
  std::string label() { return "L" + std::to_string(x_->label++); }
  void emit(const std::string &s) { x_->cur += "  " + s + "\n"; }
  void start(const std::string &l) { x_->cur += l + ":\n"; }
  const TypeP &vty(u32 v) const { return x_->f->values.at(v); }
  const std::string &opnd(u32 v) const { return x_->op.at(v); }
  std::string typed(u32 v) { return aty(vty(v)) + " " + opnd(v); }

  // Branch to a trap unless `ok` holds; the trap block runs `trap_call`.
  void check(const std::string &ok, const std::string &trap_call) {
    auto t = label(), k = label();
    emit("br i1 " + ok + ", label %" + k + ", label %" + t);
    start(t);
    emit(trap_call);
    emit("unreachable");
    start(k);
  }
  std::string trap_call(const std::string &msg) { return "call void @pg_rt_trap(ptr " + str(msg) + ")"; }

  // Split an integer (zero- or sign-extended to i128) into i64 halves.
  std::pair<std::string, std::string> halves(const std::string &v, unsigned w, bool sign) {
    std::string wide = v;
    if (w < 128) {
      wide = fresh();
      emit(wide + " = " + (sign ? "sext" : "zext") + " i" + std::to_string(w) + " " + v + " to i128");
    }
    auto lo = fresh(), sh = fresh(), hi = fresh();
    emit(lo + " = trunc i128 " + wide + " to i64");
    emit(sh + " = lshr i128 " + wide + ", 64");
    emit(hi + " = trunc i128 " + sh + " to i64");
    return {lo, hi};
  }

  // An integer value as i64 for indexing, after a bounds check against len.
  std::string index(u32 iv, u64 len) {
    const TypeP &it = vty(iv);
    if (it->kind != Type::Int) throw Unsupported("non-integer index");
    unsigned w = bits(it->ity);
    std::string i128 = opnd(iv);
    if (w < 128) {
      i128 = fresh();
      emit(i128 + " = zext i" + std::to_string(w) + " " + opnd(iv) + " to i128");
    }
    auto ok = fresh();
    emit(ok + " = icmp ult i128 " + i128 + ", " + std::to_string(len));
    auto t = label(), k = label();
    emit("br i1 " + ok + ", label %" + k + ", label %" + t);
    start(t);
    auto [lo, hi] = halves(i128, 128, false);
    emit("call void @pg_rt_trap_index(i64 " + std::to_string(len) + ", i64 " + lo + ", i64 " + hi + ")");
    emit("unreachable");
    start(k);
    auto r = fresh();
    emit(r + " = trunc i128 " + i128 + " to i64");
    return r;
  }

  // Pointer to the place `base.path` (base points to a value of type t).
  std::pair<std::string, TypeP> place(std::string base, TypeP t, const std::vector<Proj> &path) {
    for (auto &p : path) {
      auto r = fresh();
      if (!p.index) {
        if (t->kind != Type::Tuple && t->kind != Type::Struct) throw Unsupported("field of a non-aggregate");
        auto fs = fields(t);
        emit(r + " = getelementptr inbounds " + ty(t) + ", ptr " + base + ", i32 0, i32 " + std::to_string(p.n));
        t = fs.at(p.n);
      } else {
        if (t->kind != Type::Array) throw Unsupported("index of a non-array");
        auto i = index(p.n, t->len);
        emit(r + " = getelementptr inbounds " + ty(t) + ", ptr " + base + ", i64 0, i64 " + i);
        t = t->inner;
      }
      base = r;
    }
    return {base, t};
  }
  std::string slot(u32 s) const { return "%s" + std::to_string(s); }

  TypeP deref(u32 r) const {
    const TypeP &t = vty(r);
    if (t->kind != Type::Ref) throw Unsupported("dereference of a non-reference");
    return t->inner;
  }

  // ---- floating-point arithmetic (IEEE 754, never fast-math)

  // LLVM literal of a float constant: the bits of the value as a double. An
  // `f32` constant is rounded to its type first (the interpreter's `as f32`).
  static std::string flit(u64 bits, FloatTy t) {
    if (t == FloatTy::F32) {
      double d;
      std::memcpy(&d, &bits, sizeof d);
      d = static_cast<float>(d);
      std::memcpy(&bits, &d, sizeof d);
    }
    static const char *hex = "0123456789ABCDEF";
    std::string s = "0x";
    for (int k = 60; k >= 0; k -= 4) s.push_back(hex[(bits >> k) & 15]);
    return s;
  }

  void float_bin(const Inst &i) {
    const TypeP &t = vty(i.a), &bt = vty(i.b);
    std::string T = ty(t), r = opnd(i.result), a = opnd(i.a), b = opnd(i.b);
    bool f32 = t->fty == FloatTy::F32;
    if (i.ov != Ov::Trap) inconsistent("overflow mode on floats");
    // `%` and `**` are computed in f64 and rounded, as the interpreter does.
    auto wide = [&](const std::string &v) {
      if (!f32) return v;
      auto w = fresh();
      emit(w + " = fpext float " + v + " to double");
      return w;
    };
    auto narrow = [&](const std::string &rhs) {
      auto w = f32 ? fresh() : r;
      emit(w + " = " + rhs);
      if (f32) emit(r + " = fptrunc double " + w + " to float");
    };
    switch (i.bop) {
    case BinOp::Add: emit(r + " = fadd " + T + " " + a + ", " + b); return;
    case BinOp::Sub: emit(r + " = fsub " + T + " " + a + ", " + b); return;
    case BinOp::Mul: emit(r + " = fmul " + T + " " + a + ", " + b); return;
    case BinOp::Div: emit(r + " = fdiv " + T + " " + a + ", " + b); return;
    case BinOp::Rem: {
      auto x = wide(a), y = wide(b);
      narrow("frem double " + x + ", " + y);
      return;
    }
    case BinOp::Pow: {
      if (bt->kind == Type::Float) {
        auto x = wide(a), y = wide(b);
        narrow("call double @pg_rt_pow(double " + x + ", double " + y + ")");
        return;
      }
      if (bt->kind != Type::Int) inconsistent("exponent type");
      unsigned w = bits(bt->ity);
      bool sg = is_signed(bt->ity);
      std::string B = ty(bt), e = b;
      if (w >= 32) {
        // The exponent must fit an i32.
        auto n = w == 32 ? b : fresh();
        if (w > 32) emit(n + " = trunc " + B + " " + b + " to i32");
        auto ok = fresh();
        if (sg) {
          auto back = w == 32 ? b : fresh();
          if (w > 32) emit(back + " = sext i32 " + n + " to " + B);
          emit(ok + " = icmp eq " + B + " " + back + ", " + b);
        } else {
          emit(ok + " = icmp ule " + B + " " + b + ", 2147483647");
        }
        check(ok, trap_call("float exponent out of range for powi"));
        e = n;
      } else {
        e = fresh();
        emit(e + " = " + (sg ? "sext " : "zext ") + B + " " + b + " to i32");
      }
      emit(r + " = call " + T + (f32 ? " @pg_rt_powif(" : " @pg_rt_powi(") + T + " " + a + ", i32 " + e + ")");
      return;
    }
    default: inconsistent("bitwise operation on floats");
    }
  }

  // ---- integer arithmetic

  void bin(const Inst &i) {
    const TypeP &t = vty(i.a);
    std::string r = opnd(i.result);
    if (t->kind == Type::Bool) {
      const char *o = i.bop == BinOp::And ? "and" : i.bop == BinOp::Or ? "or" : "xor";
      emit(r + " = " + o + " i1 " + opnd(i.a) + ", " + opnd(i.b));
      return;
    }
    if (t->kind == Type::Float) return float_bin(i);
    if (t->kind != Type::Int) throw Unsupported("non-integer arithmetic");
    unsigned w = bits(t->ity);
    bool sg = is_signed(t->ity);
    std::string T = "i" + std::to_string(w), a = opnd(i.a), b = opnd(i.b);
    std::string tyname = name(t->ity);
    std::string ovmsg = std::string("attempt to ") + verb(i.bop) + " with overflow (`" + tyname + "`)";
    switch (i.bop) {
    case BinOp::And: case BinOp::Or: case BinOp::Xor: {
      const char *o = i.bop == BinOp::And ? "and" : i.bop == BinOp::Or ? "or" : "xor";
      emit(r + " = " + o + " " + T + " " + a + ", " + b);
      return;
    }
    case BinOp::Add: case BinOp::Sub: case BinOp::Mul: {
      const char *base = i.bop == BinOp::Add ? "add" : i.bop == BinOp::Sub ? "sub" : "mul";
      if (i.ov == Ov::Wrap) {
        emit(r + " = " + base + " " + T + " " + a + ", " + b);
        return;
      }
      if (i.ov == Ov::Sat && i.bop != BinOp::Mul) {
        std::string in = std::string("@llvm.") + (sg ? "s" : "u") + base + ".sat." + T;
        decls_.insert("declare " + T + " " + in + "(" + T + ", " + T + ")");
        emit(r + " = call " + T + " " + in + "(" + T + " " + a + ", " + T + " " + b + ")");
        return;
      }
      std::string in = std::string("@llvm.") + (sg ? "s" : "u") + base + ".with.overflow." + T;
      std::string pt = "{ " + T + ", i1 }";
      decls_.insert("declare " + pt + " " + in + "(" + T + ", " + T + ")");
      auto p = fresh(), o = fresh(), v = fresh();
      emit(p + " = call " + pt + " " + in + "(" + T + " " + a + ", " + T + " " + b + ")");
      emit(o + " = extractvalue " + pt + " " + p + ", 1");
      if (i.ov == Ov::Trap) {
        auto nok = fresh();
        emit(nok + " = xor i1 " + o + ", true");
        check(nok, trap_call(ovmsg));
        emit(r + " = extractvalue " + pt + " " + p + ", 0");
        return;
      }
      // Saturating multiply: on overflow the sign of the true product decides.
      emit(v + " = extractvalue " + pt + " " + p + ", 0");
      std::string bound;
      if (sg) {
        auto na = fresh(), nb = fresh(), neg = fresh();
        emit(na + " = icmp slt " + T + " " + a + ", 0");
        emit(nb + " = icmp slt " + T + " " + b + ", 0");
        emit(neg + " = xor i1 " + na + ", " + nb);
        bound = fresh();
        U128 mn{0, 0}, mx{~0ull, ~0ull};
        if (w == 128) { mn = {0, 1ull << 63}; mx = {~0ull, ~0ull >> 1}; }
        else if (w == 64) { mn = {1ull << 63, 0}; mx = {~0ull >> 1, 0}; }
        else { mn = {1ull << (w - 1), 0}; mx = {(1ull << (w - 1)) - 1, 0}; }
        emit(bound + " = select i1 " + neg + ", " + T + " " + lit(mn, w) + ", " + T + " " + lit(mx, w));
      } else {
        bound = "-1";
      }
      emit(r + " = select i1 " + o + ", " + T + " " + bound + ", " + T + " " + v);
      return;
    }
    case BinOp::Div: case BinOp::Rem: {
      auto nz = fresh();
      emit(nz + " = icmp ne " + T + " " + b + ", 0");
      check(nz, trap_call(i.bop == BinOp::Div ? "attempt to divide by zero"
                                               : "attempt to calculate the remainder with a divisor of zero"));
      // An unsigned division by a constant power of two is a shift.
      if (w == 128 && !sg)
        if (unsigned k = power_of_two(b); k < 128) {
          if (i.bop == BinOp::Div) emit(r + " = lshr i128 " + a + ", " + std::to_string(k));
          else emit(r + " = and i128 " + a + ", " + lit(k < 64 ? U128{(1ull << k) - 1, 0} : U128{~0ull, (1ull << (k - 64)) - 1}, 128));
          return;
        }
      // 128-bit division goes through our own IR helper: LLVM lowers
      // `udiv/sdiv/urem/srem i128` to compiler-rt calls (__divti3 ...),
      // which MSVC's runtime does not provide (spec/native.md §3).
      auto div = [&](const char *op, const std::string &x, const std::string &y) {
        if (w == 128)
          emit(r + " = call i128 " + div128_helper(op) + "(i128 " + x + ", i128 " + y + ")");
        else
          emit(r + " = " + op + " " + T + " " + x + ", " + y);
      };
      if (!sg) {
        div(i.bop == BinOp::Div ? "udiv" : "urem", a, b);
        return;
      }
      auto m1 = fresh();
      emit(m1 + " = icmp eq " + T + " " + b + ", -1");
      if (i.bop == BinOp::Div) {
        U128 mn = w == 128 ? U128{0, 1ull << 63} : U128{w == 64 ? 1ull << 63 : 1ull << (w - 1), 0};
        auto isMin = fresh(), bad = fresh(), ok = fresh();
        emit(isMin + " = icmp eq " + T + " " + a + ", " + lit(mn, w));
        emit(bad + " = and i1 " + isMin + ", " + m1);
        emit(ok + " = xor i1 " + bad + ", true");
        check(ok, trap_call(ovmsg));
        div("sdiv", a, b);
      } else {
        // MIN % -1 = 0 (Phase 0 §7); x % 1 = 0 as well, and srem by -1 is UB.
        auto sb = fresh();
        emit(sb + " = select i1 " + m1 + ", " + T + " 1, " + T + " " + b);
        div("srem", a, sb);
      }
      return;
    }
    case BinOp::Shl: case BinOp::Shr: {
      const TypeP &bt = vty(i.b);
      if (bt->kind != Type::Int) throw Unsupported("non-integer shift amount");
      unsigned bw = bits(bt->ity);
      std::string B = "i" + std::to_string(bw);
      auto ok = fresh();
      emit(ok + " = icmp ult " + B + " " + b + ", " + lit(U128{w, 0}, bw));
      auto t = label(), k = label();
      emit("br i1 " + ok + ", label %" + k + ", label %" + t);
      start(t);
      auto [lo, hi] = halves(b, bw, false);
      emit("call void @pg_rt_trap_shift(i64 " + lo + ", i64 " + hi + ", ptr " + str(tyname) + ", i32 " +
           std::to_string(w) + ")");
      emit("unreachable");
      start(k);
      std::string amt = b;
      if (bw != w) {
        amt = fresh();
        emit(amt + " = " + (bw > w ? "trunc " : "zext ") + B + " " + b + " to " + T);
      }
      const char *o = i.bop == BinOp::Shl ? "shl" : sg ? "ashr" : "lshr";
      emit(r + " = " + o + " " + T + " " + a + ", " + amt);
      return;
    }
    case BinOp::Pow: {
      const TypeP &bt = vty(i.b);
      if (bt->kind != Type::Int) throw Unsupported("non-integer exponent");
      std::string h = pow_helper(t->ity, bt->ity);
      emit(r + " = call " + T + " " + h + "(" + T + " " + a + ", " + ty(bt) + " " + b + ")");
      return;
    }
    }
  }

  // `x ** y` with the interpreter's semantics: an exponent beyond u32 traps
  // unless the base is an unsigned 0 or 1; otherwise the exact power must
  // fit the type. |x| >= 2 overflows within the type's bit width, so the
  // multiplication loop is bounded; 0, 1 and -1 are answered directly.
  // 128-bit `udiv`, `urem`, `sdiv`, `srem` (truncating, as LLVM's): one
  // 64-bit division when both operands fit, otherwise the runtime.
  // log2 of a literal operand that is a power of two, else 128.
  static unsigned power_of_two(const std::string &literal) {
    if (literal.empty() || literal[0] < '0' || literal[0] > '9') return 128;
    for (unsigned k = 0; k < 127; ++k)
      if (literal == lit(k < 64 ? U128{1ull << k, 0} : U128{0, 1ull << (k - 64)}, 128)) return k;
    return 128;
  }
  std::string div128_helper(const char *op) {
    std::string nm = std::string("@pg.") + op + "128";
    if (!helper_names_.insert(nm).second) return nm;
    if (helper_names_.insert("@pg.udivmod128").second) {
      // Little-endian halves, which is how the targets store an i128.
      decls_.insert("declare void @pg_rt_udivmod128(i64, i64, i64, i64, ptr nocapture) nounwind");
      helpers_ +=
          "define internal { i128, i128 } @pg.udivmod128(i128 %n, i128 %d) {\n"
          "entry:\n"
          "  %out = alloca [2 x i128]\n"
          "  %nl = trunc i128 %n to i64\n"
          "  %dl = trunc i128 %d to i64\n"
          "  %both = or i128 %n, %d\n"
          "  %small = icmp ult i128 %both, 18446744073709551616\n"
          "  br i1 %small, label %one, label %two\n"
          "one:\n"
          "  %q1 = udiv i64 %nl, %dl\n"
          "  %r1 = urem i64 %nl, %dl\n"
          "  %q1w = zext i64 %q1 to i128\n"
          "  %r1w = zext i64 %r1 to i128\n"
          "  br label %done\n"
          "two:\n"
          "  %ns = lshr i128 %n, 64\n"
          "  %nh = trunc i128 %ns to i64\n"
          "  %ds = lshr i128 %d, 64\n"
          "  %dh = trunc i128 %ds to i64\n"
          "  call void @pg_rt_udivmod128(i64 %nl, i64 %nh, i64 %dl, i64 %dh, ptr %out)\n"
          "  %q2 = load i128, ptr %out\n"
          "  %rp = getelementptr inbounds [2 x i128], ptr %out, i32 0, i32 1\n"
          "  %r2 = load i128, ptr %rp\n"
          "  br label %done\n"
          "done:\n"
          "  %q = phi i128 [ %q1w, %one ], [ %q2, %two ]\n"
          "  %r = phi i128 [ %r1w, %one ], [ %r2, %two ]\n"
          "  %res0 = insertvalue { i128, i128 } poison, i128 %q, 0\n"
          "  %res = insertvalue { i128, i128 } %res0, i128 %r, 1\n"
          "  ret { i128, i128 } %res\n"
          "}\n\n";
    }
    std::string o = "define internal i128 " + nm + "(i128 %a, i128 %b) {\nentry:\n";
    bool sgn = op[0] == 's', quot = std::string(op).find("div") != std::string::npos;
    if (sgn) {
      // |x| as unsigned (|MIN| = 2^127 is exact); quotient negative when the
      // signs differ, remainder takes the dividend's sign.
      o += "  %an = icmp slt i128 %a, 0\n  %bn = icmp slt i128 %b, 0\n"
           "  %na = sub i128 0, %a\n  %nb = sub i128 0, %b\n"
           "  %ua = select i1 %an, i128 %na, i128 %a\n  %ub = select i1 %bn, i128 %nb, i128 %b\n"
           "  %qr = call { i128, i128 } @pg.udivmod128(i128 %ua, i128 %ub)\n";
      if (quot)
        o += "  %uq = extractvalue { i128, i128 } %qr, 0\n  %neg = xor i1 %an, %bn\n"
             "  %nq = sub i128 0, %uq\n  %v = select i1 %neg, i128 %nq, i128 %uq\n";
      else
        o += "  %ur = extractvalue { i128, i128 } %qr, 1\n"
             "  %nr = sub i128 0, %ur\n  %v = select i1 %an, i128 %nr, i128 %ur\n";
    } else {
      o += "  %qr = call { i128, i128 } @pg.udivmod128(i128 %a, i128 %b)\n";
      o += std::string("  %v = extractvalue { i128, i128 } %qr, ") + (quot ? "0" : "1") + "\n";
    }
    o += "  ret i128 %v\n}\n\n";
    helpers_ += o;
    return nm;
  }

  std::string pow_helper(IntTy t, IntTy e) {
    std::string nm = std::string("@\"pg.pow.") + name(t) + "." + name(e) + "\"";
    if (!helper_names_.insert(nm).second) return nm;
    unsigned w = bits(t), ew = bits(e);
    bool sg = is_signed(t);
    std::string T = "i" + std::to_string(w), E = "i" + std::to_string(ew);
    std::string msg = str(std::string("attempt to exponentiate with overflow (`") + name(t) + "`)");
    std::string mul = std::string("@llvm.") + (sg ? "s" : "u") + "mul.with.overflow." + T;
    decls_.insert("declare { " + T + ", i1 } " + mul + "(" + T + ", " + T + ")");
    std::ostringstream o;
    o << "define internal " << T << " " << nm << "(" << T << " %x, " << E << " %y) {\n";
    o << "entry:\n";
    if (ew < 128) o << "  %y128 = zext " << E << " %y to i128\n";
    else o << "  %y128 = add i128 %y, 0\n";
    o << "  %huge = icmp ugt i128 %y128, 4294967295\n";
    o << "  br i1 %huge, label %huge_e, label %norm\n";
    o << "huge_e:\n";
    if (sg) {
      o << "  br label %trap\n";
    } else {
      o << "  %small = icmp ule " << T << " %x, 1\n";
      o << "  br i1 %small, label %ret_x, label %trap\n";
      o << "ret_x:\n  ret " << T << " %x\n";
    }
    o << "trap:\n  call void @pg_rt_trap(ptr " << msg << ")\n  unreachable\n";
    o << "norm:\n";
    o << "  %e = trunc i128 %y128 to i32\n";
    o << "  %ez = icmp eq i32 %e, 0\n";
    o << "  br i1 %ez, label %ret1, label %c0\n";
    o << "ret1:\n  ret " << T << " 1\n";
    o << "c0:\n  %x0 = icmp eq " << T << " %x, 0\n  br i1 %x0, label %ret0, label %c1\n";
    o << "ret0:\n  ret " << T << " 0\n";
    o << "c1:\n  %x1 = icmp eq " << T << " %x, 1\n  br i1 %x1, label %ret1, label %cm1\n";
    o << "cm1:\n";
    if (sg) {
      o << "  %xm1 = icmp eq " << T << " %x, -1\n  br i1 %xm1, label %parity, label %loop\n";
      o << "parity:\n  %odd = trunc i32 %e to i1\n  %pr = select i1 %odd, " << T << " -1, " << T
        << " 1\n  ret " << T << " %pr\n";
    } else {
      o << "  br label %loop\n";
    }
    o << "loop:\n";
    o << "  %acc = phi " << T << " [ 1, %" << (sg ? "cm1" : "cm1") << " ], [ %acc2, %body ]\n";
    o << "  %k = phi i32 [ %e, %cm1 ], [ %k2, %body ]\n";
    o << "  %p = call { " << T << ", i1 } " << mul << "(" << T << " %acc, " << T << " %x)\n";
    o << "  %ov = extractvalue { " << T << ", i1 } %p, 1\n";
    o << "  br i1 %ov, label %trap, label %body\n";
    o << "body:\n";
    o << "  %acc2 = extractvalue { " << T << ", i1 } %p, 0\n";
    o << "  %k2 = sub i32 %k, 1\n";
    o << "  %done = icmp eq i32 %k2, 0\n";
    o << "  br i1 %done, label %out, label %loop\n";
    o << "out:\n  ret " << T << " %acc2\n}\n\n";
    helpers_ += o.str();
    return nm;
  }

  // pg.call.fn<k>(value, args...): call the function a function value holds.
  // The depth argument is the callee's: this frame does not count.
  std::string call_helper(const TypeP &t) {
    const Sum &sum = sum_of(t);
    std::string nm = "@pg.call." + sum.id;
    if (!helper_names_.insert(nm).second) return nm;
    bool mem = large(t->inner);  // the result goes through a pointer
    std::string R = mem ? "void" : ty(t->inner), params = (mem ? "ptr %ret, " : "") + aty(t) + " %f", args;
    for (std::size_t k = 0; k < t->elems.size(); ++k) {
      params += ", " + aty(t->elems[k]) + " %x" + std::to_string(k);
      args += ", " + aty(t->elems[k]) + " %x" + std::to_string(k);
    }
    params += ", i64 %depth";
    args += ", i64 %depth";
    std::string body = helper_body([&] {
      part("%f", t, {0}, nullptr, "%tag");
      std::string sw = "switch i32 %tag, label %bad [";
      for (std::size_t k = 0; k < sum.variants.size(); ++k)
        sw += " i32 " + std::to_string(k) + ", label %case" + std::to_string(k);
      emit(sw + " ]");
      for (std::size_t k = 0; k < sum.variants.size(); ++k) {
        start("case" + std::to_string(k));
        std::string all = mem ? ", ptr %ret" : "";
        auto &caps = sum.variants[k].fields;
        for (std::size_t j = 0; j < caps.size(); ++j) {
          all += ", " + aty(caps[j]) + " " + part("%f", t, {k + 1, j}, caps[j]);
        }
        all += args;
        std::string call = "call " + R + " " + fname(sum.variants[k].func) + "(" + (all.empty() ? "" : all.substr(2)) + ")";
        if (mem) {
          emit(call);
          emit("ret void");
        } else {
          auto r = fresh();
          emit(r + " = " + call);
          emit("ret " + R + " " + r);
        }
      }
      start("bad");
      emit(trap_call("reached unreachable code (compiler bug)"));
      emit("unreachable");
    });
    helpers_ += "define internal " + R + " " + nm + "(" + params + ") {\nentry:\n" + body + "}\n\n";
    return nm;
  }

  // Run `body` with a fresh function state and return the code it emits
  // (helpers are generated while a function is being emitted).
  template <typename F>
  std::string helper_body(F body) {
    Fx fx;
    Fx *saved = x_;
    x_ = &fx;
    body();
    x_ = saved;
    return fx.allocas + fx.cur;
  }

  // pg.fill.m<k>(ptr, element): fill an array with one value. Not inlined:
  // LLVM would unroll the loops of nested fills and split the arrays into
  // thousands of variables, which took it minutes.
  std::string fill_helper(const TypeP &t) {
    std::string nm = mem_name("fill", t);
    if (!helper_names_.insert(nm).second) return nm;
    std::string body = helper_body([&] {
      emit("br label %head");
      start("head");
      emit("%k = phi i64 [ 0, %entry ], [ %k2, %body ]");
      emit("%more = icmp ult i64 %k, " + std::to_string(t->len));
      emit("br i1 %more, label %body, label %done");
      start("body");
      emit("%p = getelementptr inbounds " + ty(t) + ", ptr %to, i64 0, i64 %k");
      write("%p", "%x", t->inner);
      emit("%k2 = add i64 %k, 1");
      emit("br label %head");
      start("done");
      emit("ret void");
    });
    helpers_ += "define internal void " + nm + "(ptr noalias nocapture %to, " +
                (large(t->inner) ? "ptr noalias nocapture readonly" : ty(t->inner)) + " %x) noinline {\nentry:\n" + body + "}\n\n";
    return nm;
  }

  // Equality of two values of an enum or function type: equal tags and, for the active
  // variant only, equal payloads.
  std::string sum_eq_helper(const TypeP &t) {
    std::string nm = "@pg.eq." + sum_of(t).id;
    if (!helper_names_.insert(nm).second) return nm;
    std::string T = ty(t);
    std::string body = helper_body([&] {
      emit("%ta = extractvalue " + T + " %a, 0");
      emit("%tb = extractvalue " + T + " %b, 0");
      emit("%same = icmp eq i32 %ta, %tb");
      std::string acc = "%same";
      auto &vs = sum_of(t).variants;
      for (std::size_t k = 0; k < vs.size(); ++k) {
        if (vs[k].fields.empty()) continue;
        std::string fields_eq = "true";
        for (std::size_t j = 0; j < vs[k].fields.size(); ++j) {
          std::string at = ", " + std::to_string(k + 1) + ", " + std::to_string(j);
          auto x = fresh(), y = fresh();
          emit(x + " = extractvalue " + T + " %a" + at);
          emit(y + " = extractvalue " + T + " %b" + at);
          auto e = equal(x, y, vs[k].fields[j]);
          auto n = fresh();
          emit(n + " = and i1 " + fields_eq + ", " + e);
          fields_eq = n;
        }
        auto active = fresh(), ok = fresh(), n = fresh();
        emit(active + " = icmp eq i32 %ta, " + std::to_string(k));
        emit(ok + " = select i1 " + active + ", i1 " + fields_eq + ", i1 true");
        emit(n + " = and i1 " + acc + ", " + ok);
        acc = n;
      }
      emit("ret i1 " + acc);
    });
    helpers_ += "define internal i1 " + nm + "(" + T + " %a, " + T + " %b) {\nentry:\n" + body + "}\n\n";
    return nm;
  }

  // pg.eq.m<k>(ptr, ptr): equality of two large values. Elements are compared
  // in a loop, and of an enum only the active variant.
  std::map<std::string, std::string> mem_names_;
  std::string mem_name(const char *what, const TypeP &t) {
    auto it = mem_names_.try_emplace(type_key(t), std::to_string(mem_names_.size())).first;
    return std::string("@pg.") + what + ".m" + it->second;
  }
  std::string mem_eq_helper(const TypeP &t) {
    std::string nm = mem_name("eq", t);
    if (!helper_names_.insert(nm).second) return nm;
    std::string body = helper_body([&] {
      auto all = [&](const std::vector<TypeP> &fs, const std::vector<std::size_t> &at) {
        std::string acc = "true";
        for (std::size_t k = 0; k < fs.size(); ++k) {
          auto path = at;
          path.push_back(k);
          auto x = part("%a", t, path, fs[k]), y = part("%b", t, path, fs[k]);
          auto e = equal(x, y, fs[k]);
          auto n = fresh();
          emit(n + " = and i1 " + acc + ", " + e);
          acc = n;
        }
        emit("ret i1 " + acc);
      };
      if (t->kind == Type::Array) {
        std::string T = ty(t);
        emit("br label %head");
        start("head");
        emit("%k = phi i64 [ 0, %entry ], [ %k2, %next ]");
        emit("%more = icmp ult i64 %k, " + std::to_string(t->len));
        emit("br i1 %more, label %body, label %same");
        start("body");
        emit("%p = getelementptr inbounds " + T + ", ptr %a, i64 0, i64 %k");
        emit("%q = getelementptr inbounds " + T + ", ptr %b, i64 0, i64 %k");
        std::string x = "%p", y = "%q";
        if (!large(t->inner)) {
          x = fresh(), y = fresh();
          read(x, "%p", t->inner);
          read(y, "%q", t->inner);
        }
        auto e = equal(x, y, t->inner);
        emit("br i1 " + e + ", label %next, label %differ");
        start("next");
        emit("%k2 = add i64 %k, 1");
        emit("br label %head");
        start("same");
        emit("ret i1 true");
      } else if (t->kind == Type::Enum || t->kind == Type::Fn) {
        auto &vs = sum_of(t).variants;
        part("%a", t, {0}, nullptr, "%ta");
        part("%b", t, {0}, nullptr, "%tb");
        emit("%tags = icmp eq i32 %ta, %tb");
        emit("br i1 %tags, label %which, label %differ");
        start("which");
        std::string sw = "switch i32 %ta, label %differ [";
        for (std::size_t k = 0; k < vs.size(); ++k) sw += " i32 " + std::to_string(k) + ", label %case" + std::to_string(k);
        emit(sw + " ]");
        for (std::size_t k = 0; k < vs.size(); ++k) {
          start("case" + std::to_string(k));
          all(vs[k].fields, {k + 1});
        }
      } else {
        all(fields(t), {});
        return;
      }
      start("differ");
      emit("ret i1 false");
    });
    helpers_ += "define internal i1 " + nm + "(ptr nocapture readonly %a, ptr nocapture readonly %b) {\nentry:\n" + body + "}\n\n";
    return nm;
  }

  // pg.eq.str: equal lengths, then equal bytes. LLVM inlines it and expands
  // `memcmp` against a literal into integer comparisons, so a `match` on
  // strings costs a length test and a word compare per arm.
  std::string str_eq_helper() {
    if (helper_names_.insert("@pg.eq.str").second) {
      decls_.insert("declare i32 @memcmp(ptr, ptr, i64) nounwind");
      helpers_ +=
          "define internal i1 @pg.eq.str({ ptr, i64 } %a, { ptr, i64 } %b) {\n"
          "entry:\n"
          "  %n = extractvalue { ptr, i64 } %a, 1\n"
          "  %m = extractvalue { ptr, i64 } %b, 1\n"
          "  %same = icmp eq i64 %n, %m\n"
          "  br i1 %same, label %bytes, label %differ\n"
          "bytes:\n"
          "  %p = extractvalue { ptr, i64 } %a, 0\n"
          "  %q = extractvalue { ptr, i64 } %b, 0\n"
          "  %c = call i32 @memcmp(ptr %p, ptr %q, i64 %m)\n"
          "  %r = icmp eq i32 %c, 0\n"
          "  ret i1 %r\n"
          "differ:\n"
          "  ret i1 false\n"
          "}\n\n";
    }
    return "@pg.eq.str";
  }
  // pg.cmp.str: byte order, a prefix first; negative, zero or positive.
  std::string str_cmp_helper() {
    if (helper_names_.insert("@pg.cmp.str").second) {
      decls_.insert("declare i32 @memcmp(ptr, ptr, i64) nounwind");
      helpers_ +=
          "define internal i32 @pg.cmp.str({ ptr, i64 } %a, { ptr, i64 } %b) {\n"
          "entry:\n"
          "  %p = extractvalue { ptr, i64 } %a, 0\n"
          "  %q = extractvalue { ptr, i64 } %b, 0\n"
          "  %n = extractvalue { ptr, i64 } %a, 1\n"
          "  %m = extractvalue { ptr, i64 } %b, 1\n"
          "  %shorter = icmp ult i64 %n, %m\n"
          "  %longer = icmp ugt i64 %n, %m\n"
          "  %min = select i1 %shorter, i64 %n, i64 %m\n"
          "  %c = call i32 @memcmp(ptr %p, ptr %q, i64 %min)\n"
          "  %l = zext i1 %longer to i32\n"
          "  %len = select i1 %shorter, i32 -1, i32 %l\n"
          "  %same = icmp eq i32 %c, 0\n"
          "  %r = select i1 %same, i32 %len, i32 %c\n"
          "  ret i32 %r\n"
          "}\n\n";
    }
    return "@pg.cmp.str";
  }

  // Structural equality of two values of type t (an i1 operand).
  std::string equal(const std::string &a, const std::string &b, const TypeP &t) {
    if (large(t)) {
      auto r = fresh();
      emit(r + " = call i1 " + mem_eq_helper(t) + "(ptr " + a + ", ptr " + b + ")");
      return r;
    }
    switch (t->kind) {
    case Type::Float: {
      auto r = fresh();
      emit(r + " = fcmp oeq " + ty(t) + " " + a + ", " + b);
      return r;
    }
    case Type::Str: {
      auto r = fresh();
      emit(r + " = call i1 " + str_eq_helper() + "({ ptr, i64 } " + a + ", { ptr, i64 } " + b + ")");
      return r;
    }
    case Type::Int: case Type::Bool: case Type::Char: {
      auto r = fresh();
      emit(r + " = icmp eq " + ty(t) + " " + a + ", " + b);
      return r;
    }
    case Type::Tuple: case Type::Struct: case Type::Array: {
      std::vector<TypeP> fs;
      if (t->kind == Type::Array) {
        fs.assign(t->len, t->inner);
      } else {
        fs = fields(t);
      }
      std::string acc = "true";
      for (std::size_t k = 0; k < fs.size(); ++k) {
        auto x = fresh(), y = fresh();
        emit(x + " = extractvalue " + ty(t) + " " + a + ", " + std::to_string(k));
        emit(y + " = extractvalue " + ty(t) + " " + b + ", " + std::to_string(k));
        auto e = equal(x, y, fs[k]);
        auto n = fresh();
        emit(n + " = and i1 " + acc + ", " + e);
        acc = n;
      }
      return acc;
    }
    case Type::Enum: case Type::Fn: {
      auto r = fresh();
      emit(r + " = call i1 " + sum_eq_helper(t) + "(" + ty(t) + " " + a + ", " + ty(t) + " " + b + ")");
      return r;
    }
    case Type::Ref: inconsistent("equality on references");
    default: throw Unsupported("equality on this type");
    }
  }

  void cmp(const Inst &i) {
    const TypeP &t = vty(i.a);
    std::string r = opnd(i.result);
    if (t->kind == Type::Float) {
      // Ordered comparisons: false when an operand is NaN, except `!=`.
      static const char *const p[] = {"oeq", "une", "olt", "ole", "ogt", "oge"};
      emit(r + " = fcmp " + p[static_cast<int>(i.cop)] + " " + ty(t) + " " + opnd(i.a) + ", " + opnd(i.b));
      return;
    }
    if (i.cop == CmpOp::Eq || i.cop == CmpOp::Ne) {
      if (t->kind == Type::Int || t->kind == Type::Bool || t->kind == Type::Char) {
        emit(r + " = icmp " + (i.cop == CmpOp::Eq ? "eq " : "ne ") + ty(t) + " " + opnd(i.a) + ", " + opnd(i.b));
        return;
      }
      auto e = equal(opnd(i.a), opnd(i.b), t);
      emit(r + " = xor i1 " + e + ", " + (i.cop == CmpOp::Eq ? "false" : "true"));
      return;
    }
    if (t->kind == Type::Str) {
      const char *p = i.cop == CmpOp::Lt ? "slt" : i.cop == CmpOp::Le ? "sle" : i.cop == CmpOp::Gt ? "sgt" : "sge";
      auto c = fresh();
      emit(c + " = call i32 " + str_cmp_helper() + "(" + typed(i.a) + ", " + typed(i.b) + ")");
      emit(r + " = icmp " + p + " i32 " + c + ", 0");
      return;
    }
    // `bool` has no ordering (spec/semantics.md §6); the verifier rejects it.
    if (t->kind == Type::Bool) inconsistent("ordering comparison on bool");
    if (t->kind != Type::Int && t->kind != Type::Char) throw Unsupported("ordering on this type");
    bool sg = t->kind == Type::Int && is_signed(t->ity);
    const char *p = "";
    switch (i.cop) {
    case CmpOp::Lt: p = sg ? "slt" : "ult"; break;
    case CmpOp::Le: p = sg ? "sle" : "ule"; break;
    case CmpOp::Gt: p = sg ? "sgt" : "ugt"; break;
    default: p = sg ? "sge" : "uge"; break;
    }
    emit(r + " = icmp " + p + " " + ty(t) + " " + opnd(i.a) + ", " + opnd(i.b));
  }

  void un(const Inst &i) {
    const TypeP &t = vty(i.a);
    std::string r = opnd(i.result), a = opnd(i.a);
    switch (i.uop) {
    case UnOp::Len:
      if (t->kind != Type::Str) throw Unsupported("length of a non-string");
      emit(r + " = extractvalue " + ty(t) + " " + a + ", 1");
      return;
    case UnOp::Not: emit(r + " = xor i1 " + a + ", true"); return;
    case UnOp::BitNot: emit(r + " = xor " + ty(t) + " " + a + ", -1"); return;
    case UnOp::Neg: {
      if (t->kind == Type::Float) {
        emit(r + " = fneg " + ty(t) + " " + a);
        return;
      }
      if (t->kind != Type::Int) throw Unsupported("non-integer negation");
      unsigned w = bits(t->ity);
      std::string T = ty(t);
      std::string msg = std::string("attempt to negate with overflow (`") + name(t->ity) + "`)";
      if (!is_signed(t->ity)) {
        check("false", trap_call(msg));
      } else {
        U128 mn = w == 128 ? U128{0, 1ull << 63} : U128{w == 64 ? 1ull << 63 : 1ull << (w - 1), 0};
        auto ok = fresh();
        emit(ok + " = icmp ne " + T + " " + a + ", " + lit(mn, w));
        check(ok, trap_call(msg));
      }
      emit(r + " = sub " + T + " 0, " + a);
      return;
    }
    }
  }

  void print_line(const Inst &i) {
    const TypeP &t = vty(i.a);
    std::string v = opnd(i.a);
    if (t->kind == Type::Str) {
      auto p = fresh(), n = fresh();
      emit(p + " = extractvalue " + ty(t) + " " + v + ", 0");
      emit(n + " = extractvalue " + ty(t) + " " + v + ", 1");
      emit("call void @pg_rt_write_str(ptr " + p + ", i64 " + n + ")");
    } else if (t->kind == Type::Char) {
      emit("call void @pg_rt_write_char(i32 " + v + ")");
    } else if (t->kind == Type::Int || t->kind == Type::Bool || t->kind == Type::Float) {
      print(v, t);
    } else {
      inconsistent("`print` of this type");
    }
    emit("call void @pg_rt_end_line()");
  }

  // A conversion between any two number types, defined for every value.
  void conv(const Inst &i) {
    const TypeP &from = vty(i.a), &to = i.to;
    std::string r = opnd(i.result), a = opnd(i.a), F = ty(from), T = ty(to);
    auto number = [](const TypeP &t) {
      return t->kind == Type::Int || (t->kind == Type::Float && (t->fty == FloatTy::F32 || t->fty == FloatTy::F64));
    };
    if (!number(from) || !number(to)) inconsistent("`conv` of something that is not a number");
    if (from->kind == Type::Int && to->kind == Type::Int) return cast(i);
    if (from->kind == Type::Float && to->kind == Type::Float) {
      emit(r + (F == T ? " = bitcast " : to->fty == FloatTy::F32 ? " = fptrunc " : " = fpext ") + F + " " + a + " to " + T);
      return;
    }
    if (from->kind == Type::Int) {
      bool sg = is_signed(from->ity);
      if (bits(from->ity) < 128) {
        emit(r + " = " + (sg ? "sitofp " : "uitofp ") + F + " " + a + " to " + T);
        return;
      }
      decls_.insert("declare double @pg_rt_int128_to_float(i64, i64, i32, i32) nounwind");
      std::string lo = fresh(), hs = fresh(), hi = fresh(), d = to->fty == FloatTy::F64 ? r : fresh();
      emit(lo + " = trunc i128 " + a + " to i64");
      emit(hs + " = lshr i128 " + a + ", 64");
      emit(hi + " = trunc i128 " + hs + " to i64");
      emit(d + " = call double @pg_rt_int128_to_float(i64 " + lo + ", i64 " + hi + ", i32 " + (sg ? "1" : "0") + ", i32 " +
           (to->fty == FloatTy::F64 ? "53" : "24") + ")");
      if (d != r) emit(r + " = fptrunc double " + d + " to float");  // exact, or infinity from 2^128
      return;
    }
    bool sg = is_signed(to->ity);
    if (bits(to->ity) < 128) {
      std::string f = std::string("@llvm.fpto") + (sg ? "si" : "ui") + ".sat." + T + (from->fty == FloatTy::F32 ? ".f32" : ".f64");
      decls_.insert("declare " + T + " " + f + "(" + F + ")");
      emit(r + " = call " + T + " " + f + "(" + F + " " + a + ")");
      return;
    }
    std::string nm = "@pg.float_to_int128";
    if (helper_names_.insert(nm).second) {
      decls_.insert("declare void @pg_rt_float_to_int128(double, i32, ptr nocapture) nounwind");
      helpers_ += "define internal i128 " + nm + "(double %x, i32 %signed) {\n"
                  "  %out = alloca i128\n"
                  "  call void @pg_rt_float_to_int128(double %x, i32 %signed, ptr %out)\n"
                  "  %r = load i128, ptr %out\n"
                  "  ret i128 %r\n}\n\n";
    }
    if (from->fty == FloatTy::F32) {
      std::string w = fresh();
      emit(w + " = fpext float " + a + " to double");
      a = w;
    }
    emit(r + " = call i128 " + nm + "(double " + a + ", i32 " + (sg ? "1" : "0") + ")");
  }

  void cast(const Inst &i) {
    const TypeP &from = vty(i.a);
    const TypeP &to = i.to;
    std::string r = opnd(i.result);
    if (to->kind == Type::Float) {  // exact by the verifier's losslessness rule
      if (from->kind == Type::Float)
        emit(r + " = " + "fpext " + ty(from) + " " + opnd(i.a) + " to " + ty(to));
      else if (from->kind == Type::Int)
        emit(r + " = " + (is_signed(from->ity) ? "sitofp " : "uitofp ") + ty(from) + " " + opnd(i.a) + " to " + ty(to));
      else inconsistent("cast to a float");
      return;
    }
    if (to->kind == Type::Char) {
      if (from->kind != Type::Int || from->ity != IntTy::U8) inconsistent("cast to `char`");
      emit(r + " = zext i8 " + opnd(i.a) + " to i32");
      return;
    }
    if (to->kind != Type::Int) throw Unsupported("cast to a non-integer type");
    unsigned tw = bits(to->ity);
    std::string T = ty(to);
    if (from->kind == Type::Bool) {
      emit(r + " = zext i1 " + opnd(i.a) + " to " + T);
      return;
    }
    if (from->kind != Type::Int && from->kind != Type::Char) throw Unsupported("cast from this type");
    unsigned fw = from->kind == Type::Char ? 32 : bits(from->ity);
    if (fw == tw) emit(r + " = add " + T + " " + opnd(i.a) + ", 0");
    else if (fw > tw) emit(r + " = trunc " + ty(from) + " " + opnd(i.a) + " to " + T);
    else emit(r + " = " + (from->kind == Type::Int && is_signed(from->ity) ? "sext " : "zext ") + ty(from) + " " +
              opnd(i.a) + " to " + T);
  }

  // Build an aggregate of type t from element operands.
  void build(const std::string &r, const TypeP &t, const std::vector<std::string> &elems,
             const std::vector<TypeP> &etys) {
    std::string T = ty(t), acc = "poison";
    for (std::size_t k = 0; k < elems.size(); ++k) {
      std::string n = k + 1 == elems.size() ? r : fresh();
      emit(n + " = insertvalue " + T + " " + acc + ", " + ty(etys[k]) + " " + elems[k] + ", " + std::to_string(k));
      acc = n;
    }
  }

  // Build the large aggregate r of type t: elements at `at` + k.
  void build_mem(const std::string &r, const TypeP &t, const std::vector<u32> &args, const std::string &at) {
    for (std::size_t k = 0; k < args.size(); ++k)
      write(address(r, t, at + std::to_string(k)), opnd(args[k]), vty(args[k]));
  }

  std::string temp_alloca(const TypeP &t) {
    std::string a = "%a" + std::to_string(x_->tmp++);
    x_->allocas += "  " + a + " = alloca " + ty(t) + "\n";
    return a;
  }

  // Call f; `args` starts with ", ". A large result is written by the callee
  // into this frame, which gives it storage even when it is not used.
  void call(const Inst &i, const TypeP &ret, const std::string &f, std::string args) {
    auto d = fresh();
    emit(d + " = add nuw nsw i64 %depth, 1");
    args += ", i64 " + d;
    if (large(ret)) {
      emit("call void " + f + "(ptr " + (i.has_result ? opnd(i.result) : temp_alloca(ret)) + args + ")");
      return;
    }
    std::string c = "call " + ty(ret) + " " + f + "(" + args.substr(2) + ")";
    emit(i.has_result ? opnd(i.result) + " = " + c : c);
  }

  void inst(const Inst &i) {
    const Func &f = *x_->f;
    bool produces = i.op != Op::Store && i.op != Op::StoreRef && i.op != Op::Drop && i.op != Op::Print && i.op != Op::Call;
    if (produces && !i.has_result) inconsistent("instruction without a result");
    auto rty = [&] { return vty(i.result); };
    switch (i.op) {
    case Op::Const:
      ty(vty(i.result));  // refuses `f16` and `bf16`
      return;             // literal operand
    case Op::Bin: bin(i); return;
    case Op::Un: un(i); return;
    case Op::Cmp: cmp(i); return;
    case Op::Cast: cast(i); return;
    case Op::Conv: conv(i); return;
    case Op::Print: print_line(i); return;
    case Op::Load: case Op::Move: {
      std::vector<Proj> path = i.path;
      if (i.op == Op::Move)
        for (auto n : i.args) path.push_back(Proj{false, n});
      auto [p, t] = place(slot(i.a), f.slots[i.a], path);
      read(opnd(i.result), p, t);
      return;
    }
    case Op::Store: {
      auto [p, t] = place(slot(i.a), f.slots[i.a], i.path);
      write(p, opnd(i.b), vty(i.b));
      return;
    }
    case Op::Drop:
      // No type in the native subset has a destructor: ending the owner's
      // scope has no observable effect (spec/native.md §3).
      return;
    case Op::Borrow: case Op::BorrowRef: {
      auto [p, t] = i.op == Op::Borrow ? place(slot(i.a), f.slots[i.a], i.path) : place(opnd(i.a), deref(i.a), i.path);
      emit(opnd(i.result) + " = getelementptr inbounds i8, ptr " + p + ", i64 0");
      return;
    }
    case Op::LoadRef: {
      auto [p, t] = place(opnd(i.a), deref(i.a), i.path);
      read(opnd(i.result), p, t);
      return;
    }
    case Op::StoreRef: {
      auto [p, t] = place(opnd(i.a), deref(i.a), i.path);
      write(p, opnd(i.b), vty(i.b));
      return;
    }
    case Op::Tuple: case Op::Struct: case Op::Array: {
      if (i.args.empty()) return;  // zeroinitializer operand
      if (large(rty())) return build_mem(opnd(i.result), rty(), i.args, "");
      std::vector<std::string> el;
      std::vector<TypeP> et;
      for (auto v : i.args) {
        el.push_back(opnd(v));
        et.push_back(vty(v));
      }
      build(opnd(i.result), rty(), el, et);
      return;
    }
    case Op::Repeat: {
      if (i.n == 0) return;
      const TypeP &t = rty();
      if (!large(t) && i.n <= 64) {
        build(opnd(i.result), t, std::vector<std::string>(i.n, opnd(i.a)), std::vector<TypeP>(i.n, vty(i.a)));
        return;
      }
      auto a = large(t) ? opnd(i.result) : temp_alloca(t);
      emit("call void " + fill_helper(t) + "(ptr " + a + ", " + typed(i.a) + ")");
      if (!large(t)) emit(opnd(i.result) + " = load " + ty(t) + ", ptr " + a);
      return;
    }
    case Op::Extract:
      part(opnd(i.a), vty(i.a), {i.idx}, rty(), opnd(i.result));
      return;
    case Op::ExtractIndex: {
      const TypeP &t = array(vty(i.a));
      std::string a = opnd(i.a);
      if (!large(t)) {
        a = temp_alloca(t);
        emit("store " + typed(i.a) + ", ptr " + a);
      }
      auto idx = index(i.b, t->len);
      bool alias = large(t->inner);  // only inside a large array
      auto p = alias ? opnd(i.result) : fresh();
      emit(p + " = getelementptr inbounds " + ty(t) + ", ptr " + a + ", i64 0, i64 " + idx);
      if (!alias) emit(opnd(i.result) + " = load " + ty(t->inner) + ", ptr " + p);
      return;
    }
    case Op::Call: {
      const Func &g = m_.funcs[i.a];
      std::string args;
      for (auto v : i.args) args += ", " + typed(v);
      call(i, g.ret, fname(i.a), args);
      return;
    }
    case Op::CallIndirect: {
      const TypeP &t = vty(i.a);
      if (t->kind != Type::Fn) inconsistent("indirect call of a non-function value");
      std::string args = ", " + typed(i.a);
      for (auto v : i.args) args += ", " + typed(v);
      call(i, t->inner, call_helper(t), args);
      return;
    }
    case Op::Variant: case Op::Closure: {
      // In a small value the other payloads are zero, never undefined.
      const TypeP t = rty();
      u32 variant = i.b;
      if (i.op == Op::Closure) {
        auto &vs = sum_of(t).variants;
        for (variant = 0; variant < vs.size() && vs[variant].func != i.a;) ++variant;
      }
      auto &fs = payload(t, variant);
      if (fs.size() != i.args.size()) inconsistent("variant payload arity");
      if (large(t)) {  // the other payloads stay undefined, and are never read
        emit("store i32 " + std::to_string(variant) + ", ptr " + address(opnd(i.result), t, "0"));
        return build_mem(opnd(i.result), t, i.args, std::to_string(variant + 1) + ", i32 ");
      }
      std::string T = ty(t), acc = "zeroinitializer";
      for (std::size_t k = 0; k < i.args.size(); ++k) {
        auto n = fresh();
        emit(n + " = insertvalue " + T + " " + acc + ", " + typed(i.args[k]) + ", " + std::to_string(variant + 1) + ", " +
             std::to_string(k));
        acc = n;
      }
      emit(opnd(i.result) + " = insertvalue " + T + " " + acc + ", i32 " + std::to_string(variant) + ", 0");
      return;
    }
    case Op::Tag:
      if (vty(i.a)->kind != Type::Enum) inconsistent("tag of a non-enum");
      part(opnd(i.a), vty(i.a), {0}, nullptr, opnd(i.result));
      return;
    case Op::VariantField: {
      auto &fs = payload(vty(i.a), i.b);
      if (i.idx >= fs.size()) inconsistent("payload field out of range");
      auto tag = part(opnd(i.a), vty(i.a), {0}, nullptr), ok = fresh();
      emit(ok + " = icmp eq i32 " + tag + ", " + std::to_string(i.b));
      check(ok, trap_call("payload of the wrong variant (compiler bug)"));
      part(opnd(i.a), vty(i.a), {std::size_t{i.b} + 1, i.idx}, fs[i.idx], opnd(i.result));
      return;
    }
    }
  }

  std::string func(u32 fid) {
    const Func &f = m_.funcs[fid];
    Fx fx;
    fx.f = &f;
    x_ = &fx;
    fx.op.assign(f.values.size(), "");
    // Operand text: block parameters and instruction results are named
    // %vN; integer and boolean constants and empty aggregates are literals.
    // A large value is named by its storage %mN. A large block parameter
    // also has a mailbox %gN: every edge fills the target's mailboxes, and the
    // target copies them out, so that parameters may be permuted.
    bool loops_to_entry = false;
    for (auto &b : f.blocks) {
      if (b.term.kind == Term::Br || b.term.kind == Term::CondBr) loops_to_entry |= b.term.t.block == 0;
      if (b.term.kind == Term::CondBr) loops_to_entry |= b.term.f.block == 0;
    }
    auto storage = [&](const char *name, u32 v) {
      std::string s = name + std::to_string(v);
      fx.allocas += "  " + s + " = alloca " + ty(f.values[v]) + "\n";
      return s;
    };
    for (std::size_t bn = 0; bn < f.blocks.size(); ++bn) {
      auto &b = f.blocks[bn];
      for (std::size_t k = 0; k < b.params.size(); ++k) {
        u32 p = b.params[k];
        fx.op.at(p) = "%v" + std::to_string(p);
        if (!large(f.values.at(p))) continue;
        if (bn == 0 && !loops_to_entry) {
          fx.op.at(p) = "%p" + std::to_string(k);  // the caller's storage
        } else {
          fx.op.at(p) = storage("%m", p);
          storage("%g", p);
        }
      }
      for (auto &i : b.insts) {
        if (!i.has_result) continue;
        std::string &o = fx.op.at(i.result);
        o = "%v" + std::to_string(i.result);
        if (i.op == Op::Const && i.c.kind == Const::Int) o = lit(i.c.bits, bits(i.c.ity));
        if (i.op == Op::Const && i.c.kind == Const::Str)
          o = "{ ptr " + str(i.c.s) + ", i64 " + std::to_string(i.c.s.size()) + " }";
        if (i.op == Op::Const && i.c.kind == Const::Char) o = std::to_string(i.c.ch);
        if (i.op == Op::Const && i.c.kind == Const::Float) o = flit(i.c.fbits, i.c.fty);
        if (i.op == Op::Const && i.c.kind == Const::Bool) o = i.c.b ? "true" : "false";
        bool empty = ((i.op == Op::Tuple || i.op == Op::Struct || i.op == Op::Array) && i.args.empty()) ||
                     (i.op == Op::Repeat && i.n == 0);
        if (empty) o = "zeroinitializer";
        else if (!aliases(i.op) && large(f.values.at(i.result))) o = storage("%m", i.result);
      }
    }
    // Every Br/CondBr edge goes through its own block, so that phi nodes
    // name a unique predecessor even when a PIR block is split by checks.
    std::vector<std::vector<std::pair<std::string, std::string>>> incoming(f.blocks.size());  // (label, args)
    std::vector<std::vector<std::vector<u32>>> in_args(f.blocks.size());
    std::vector<std::string> bodies(f.blocks.size());
    std::string tramps;
    for (std::size_t b = 0; b < f.blocks.size(); ++b) {
      fx.cur.clear();
      for (auto &i : f.blocks[b].insts) inst(i);
      const Term &t = f.blocks[b].term;
      auto edge = [&](const Edge &e, int k) {
        std::string l = "bb" + std::to_string(b) + ".e" + std::to_string(k);
        tramps += l + ":\n";
        for (std::size_t j = 0; j < e.args.size(); ++j)
          if (large(vty(e.args[j])))
            tramps += "  " + copy_text("%g" + std::to_string(f.blocks[e.block].params.at(j)), opnd(e.args[j]), vty(e.args[j])) + "\n";
        tramps += "  br label %bb" + std::to_string(e.block) + "\n";
        incoming[e.block].push_back({l, ""});
        in_args[e.block].push_back(e.args);
        return l;
      };
      switch (t.kind) {
      case Term::Br: emit("br label %" + edge(t.t, 0)); break;
      case Term::CondBr: {
        auto lt = edge(t.t, 0), lf = edge(t.f, 1);
        emit("br i1 " + opnd(t.v) + ", label %" + lt + ", label %" + lf);
        break;
      }
      case Term::Switch: {
        const TypeP &st = vty(t.v);
        if (st->kind != Type::Int && st->kind != Type::Bool) throw Unsupported("switch on this type");
        unsigned w = st->kind == Type::Bool ? 1 : bits(st->ity);
        std::string s = "switch " + typed(t.v) + ", label %bb" + std::to_string(t.dflt) + " [";
        for (auto &c : t.cases) {
          std::string k = st->kind == Type::Bool ? ((c.first.lo & 1) ? "true" : "false") : lit(c.first, w);
          s += " " + ty(st) + " " + k + ", label %bb" + std::to_string(c.second);
        }
        emit(s + " ]");
        for (auto &c : t.cases)
          if (!f.blocks[c.second].params.empty()) throw Unsupported("switch to a block with parameters");
        if (!f.blocks[t.dflt].params.empty()) throw Unsupported("switch to a block with parameters");
        break;
      }
      case Term::Ret: {
        bool mem = large(f.ret);
        if (mem) copy("%ret", opnd(t.v), f.ret);
        emit(mem ? "ret void" : "ret " + typed(t.v));
        break;
      }
      case Term::Trap: emit(trap_call(t.msg)); emit("unreachable"); break;
      case Term::Unreachable:
        emit(trap_call("reached unreachable code (compiler bug)"));
        emit("unreachable");
        break;
      }
      bodies[b] = fx.cur;
    }
    std::ostringstream o;
    // Large arguments are read-only storage of the caller's, a large result
    // goes to storage the caller provides.
    std::string sig = large(f.ret) ? ", ptr noalias nocapture %ret" : "";
    for (std::size_t k = 0; k < f.params.size(); ++k)
      sig += ", " + (large(f.params[k]) ? "ptr noalias nocapture readonly" : ty(f.params[k])) + " %p" + std::to_string(k);
    sig += ", i64 %depth";
    o << "define internal " << (large(f.ret) ? "void" : ty(f.ret)) << " " << fname(fid) << "(" << sig.substr(2);
    o << ") {\nentry:\n";
    for (std::size_t s = 0; s < f.slots.size(); ++s) o << "  %s" << s << " = alloca " << ty(f.slots[s]) << "\n";
    o << fx.allocas;
    if (loops_to_entry)
      for (std::size_t k = 0; k < f.blocks[0].params.size(); ++k)
        if (u32 p = f.blocks[0].params[k]; large(f.values[p]))
          o << "  " << copy_text("%g" + std::to_string(p), "%p" + std::to_string(k), f.values[p]) << "\n";
    // Call depth (spec/native.md §4): the interpreter's limit, same message.
    if (checks_depth_.count(fid))
      o << "  %deep = icmp ugt i64 %depth, " << kMaxDepth << "\n"
        << "  br i1 %deep, label %overflow, label %bb0\n"
        << "overflow:\n  call void @pg_rt_trap(ptr " << str("stack overflow (call depth limit reached)")
        << ")\n  unreachable\n";
    else
      o << "  br label %bb0\n";
    for (std::size_t b = 0; b < f.blocks.size(); ++b) {
      o << "bb" << b << ":\n";
      const auto &params = f.blocks[b].params;
      for (std::size_t k = 0; k < params.size(); ++k) {
        u32 p = params[k];
        if (large(f.values[p])) continue;
        o << "  %v" << p << " = phi " << ty(f.values[p]);
        bool first = true;
        if (b == 0) {
          o << " [ %p" << k << ", %entry ]";
          first = false;
        }
        for (std::size_t e = 0; e < incoming[b].size(); ++e) {
          o << (first ? " " : ", ") << "[ " << fx.op.at(in_args[b][e].at(k)) << ", %" << incoming[b][e].first << " ]";
          first = false;
        }
        o << "\n";
      }
      for (u32 p : params)
        if (fx.op.at(p)[1] == 'm') o << "  " << copy_text(fx.op.at(p), "%g" + std::to_string(p), f.values[p]) << "\n";
      o << bodies[b];
    }
    o << tramps << "}\n\n";
    x_ = nullptr;
    return o.str();
  }

  // ---- result printing (interp::show) in the generated `main`

  void print(const std::string &v, const TypeP &t) {
    auto s = [&](const std::string &text) { emit("call void @pg_rt_print_str(ptr " + str(text) + ")"); };
    if (large(t) && t->kind == Type::Array) {
      emit("call void " + array_show_helper(t) + "(ptr " + v + ")");
      return;
    }
    switch (t->kind) {
    case Type::Int: {
      auto [lo, hi] = halves(v, bits(t->ity), is_signed(t->ity));
      emit("call void @pg_rt_print_int(i64 " + lo + ", i64 " + hi + ", i32 " + (is_signed(t->ity) ? "1" : "0") + ")");
      return;
    }
    case Type::Bool: {
      auto p = fresh();
      emit(p + " = select i1 " + v + ", ptr " + str("true") + ", ptr " + str("false"));
      emit("call void @pg_rt_print_str(ptr " + p + ")");
      return;
    }
    case Type::Float: {
      std::string d = v;
      if (t->fty == FloatTy::F32) {
        d = fresh();
        emit(d + " = fpext float " + v + " to double");
      }
      emit("call void @pg_rt_print_float(double " + d + ", i32 " + (t->fty == FloatTy::F32 ? "1" : "0") + ")");
      return;
    }
    case Type::Char: emit("call void @pg_rt_print_char(i32 " + v + ")"); return;
    case Type::Str: {
      auto p = fresh(), n = fresh();
      emit(p + " = extractvalue { ptr, i64 } " + v + ", 0");
      emit(n + " = extractvalue { ptr, i64 } " + v + ", 1");
      emit("call void @pg_rt_print_text(ptr " + p + ", i64 " + n + ")");
      return;
    }
    case Type::Tuple: case Type::Array: case Type::Struct: {
      std::vector<TypeP> fs;
      if (t->kind == Type::Array) {
        fs.assign(t->len, t->inner);
      } else {
        fs = fields(t);
      }
      if (t->kind == Type::Struct) s(m_.structs[t->id].name + " { ");
      else s(t->kind == Type::Tuple ? "(" : "[");
      for (std::size_t k = 0; k < fs.size(); ++k) {
        if (k) s(", ");
        if (t->kind == Type::Struct) s(m_.structs[t->id].fields[k].first + ": ");
        print(part(v, t, {k}, fs[k]), fs[k]);
      }
      s(t->kind == Type::Struct ? " }" : t->kind == Type::Tuple ? ")" : "]");
      return;
    }
    case Type::Enum: case Type::Fn:
      emit("call void " + sum_show_helper(t) + "(" + aty(t) + " " + v + ")");
      return;
    default: throw Unsupported("printing a result of this type");
    }
  }

  // pg.show.m<k>(ptr): prints a large array, element by element in a loop.
  std::string array_show_helper(const TypeP &t) {
    std::string nm = mem_name("show", t);
    if (!helper_names_.insert(nm).second) return nm;
    std::string body = helper_body([&] {
      emit("call void @pg_rt_print_str(ptr " + str("[") + ")");
      emit("br label %head");
      start("head");
      emit("%k = phi i64 [ 0, %entry ], [ %k2, %body ]");
      emit("%more = icmp ult i64 %k, " + std::to_string(t->len));
      emit("br i1 %more, label %body, label %done");
      start("body");
      emit("%first = icmp eq i64 %k, 0");
      emit("%sep = select i1 %first, ptr " + str("") + ", ptr " + str(", "));
      emit("call void @pg_rt_print_str(ptr %sep)");
      emit("%p = getelementptr inbounds " + ty(t) + ", ptr %v, i64 0, i64 %k");
      std::string e = "%p";
      if (!large(t->inner)) read(e = fresh(), "%p", t->inner);
      print(e, t->inner);
      emit("%k2 = add i64 %k, 1");
      emit("br label %head");
      start("done");
      emit("call void @pg_rt_print_str(ptr " + str("]") + ")");
      emit("ret void");
    });
    helpers_ += "define internal void " + nm + "(ptr %v) {\nentry:\n" + body + "}\n\n";
    return nm;
  }

  // Prints a function value, `<fn name>`, or an enum value: `Name` or `Name(field, ...)` for its variant.
  std::string sum_show_helper(const TypeP &t) {
    std::string nm = "@pg.show." + sum_of(t).id;
    if (!helper_names_.insert(nm).second) return nm;
    std::string T = aty(t);
    std::string body = helper_body([&] {
      auto s = [&](const std::string &text) { emit("call void @pg_rt_print_str(ptr " + str(text) + ")"); };
      auto &vs = sum_of(t).variants;
      part("%v", t, {0}, nullptr, "%tag");
      std::string sw = "switch i32 %tag, label %bad [";
      for (std::size_t k = 0; k < vs.size(); ++k) sw += " i32 " + std::to_string(k) + ", label %case" + std::to_string(k);
      emit(sw + " ]");
      for (std::size_t k = 0; k < vs.size(); ++k) {
        start("case" + std::to_string(k));
        if (t->kind == Type::Fn) {
          s("<fn " + vs[k].name + ">");
          emit("ret void");
          continue;
        }
        auto &fs = vs[k].fields;
        s(vs[k].name + (fs.empty() ? "" : "("));
        for (std::size_t j = 0; j < fs.size(); ++j) {
          if (j) s(", ");
          print(part("%v", t, {k + 1, j}, fs[j]), fs[j]);
        }
        if (!fs.empty()) s(")");
        emit("ret void");
      }
      start("bad");
      emit(trap_call("reached unreachable code (compiler bug)"));
      emit("unreachable");
    });
    helpers_ += "define internal void " + nm + "(" + T + " %v) {\nentry:\n" + body + "}\n\n";
    return nm;
  }

  // `main` runs the program on a thread with a large stack (pg_rt_run), so
  // the depth limit, not the platform's default stack, decides overflow.
  std::string main_wrapper() {
    const Func &f = m_.funcs[m_.entry];
    Fx fx;
    fx.f = &f;
    x_ = &fx;
    bool mem = large(f.ret);
    if (mem) fx.allocas += "  %r = alloca " + ty(f.ret) + "\n";
    std::string call = mem ? "call void " + fname(m_.entry) + "(ptr %r, i64 1)" : "call " + ty(f.ret) + " " + fname(m_.entry) + "(i64 1)";
    if (f.ret->is_unit()) {
      emit(call);
    } else {
      emit(mem ? call : "%r = " + call);
      print("%r", f.ret);
      emit("call void @pg_rt_print_str(ptr " + str("\n") + ")");
    }
    emit("ret void");
    std::string out = "define internal void @pg.program() {\nentry:\n" + fx.allocas + fx.cur + "}\n\n";
    out += "define i32 @main() {\nentry:\n  call void @pg_rt_run(ptr @pg.program)\n  ret i32 0\n}\n";
    x_ = nullptr;
    return out;
  }
};

}  // namespace

std::string emit_llvm(const Module &m) { return Emitter(m).run(); }

}  // namespace pegasus::native
