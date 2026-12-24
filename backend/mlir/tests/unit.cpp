// Unit tests for the PIRB <-> MLIR bridge on hand-built modules: shapes the
// corpus does not produce (spec/mlir.md §3).
#include "pegasus/mlir/Bridge.h"
#include "pegasus/mlir/Lowering.h"
#include "pegasus/mlir/PegasusDialect.h"
#include "pirb_write.hpp"

#include "mlir/Dialect/Func/IR/FuncOps.h"
#include "mlir/Dialect/LLVMIR/LLVMDialect.h"
#include "mlir/IR/Builders.h"

#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdio>
#include <map>
#include <string>
#include <vector>

using namespace pegasus;

static int failures = 0;
#define CHECK(c, what)                                    \
  do {                                                    \
    if (!(c)) {                                           \
      std::fprintf(stderr, "FAILED: %s\n", what);         \
      ++failures;                                         \
    }                                                     \
  } while (0)

static pir::TypeP intTy(pir::IntTy k) {
  auto t = std::make_shared<pir::Type>();
  t->kind = pir::Type::Int;
  t->ity = k;
  return t;
}
static pir::TypeP boolTy() {
  auto t = std::make_shared<pir::Type>();
  t->kind = pir::Type::Bool;
  return t;
}

// fn count(n: u32) -> u32: bb0(n) loops to itself until n == 0. bb0 has a
// predecessor, so the importer must add a separate entry block.
static pir::Module loopToEntry() {
  pir::Module m;  // flags = kFlagUnverified: hand-built, never verified
  pir::Func f;
  f.name = "count";
  f.params = {intTy(pir::IntTy::U32)};
  f.ret = intTy(pir::IntTy::U32);
  f.values = {intTy(pir::IntTy::U32), intTy(pir::IntTy::U32), boolTy(), intTy(pir::IntTy::U32)};
  pir::Block b0;
  b0.params = {0};
  pir::Inst zero;
  zero.has_result = true;
  zero.result = 1;
  zero.op = pir::Op::Const;
  zero.c.kind = pir::Const::Int;
  zero.c.ity = pir::IntTy::U32;
  pir::Inst cmp;
  cmp.has_result = true;
  cmp.result = 2;
  cmp.op = pir::Op::Cmp;
  cmp.cop = pir::CmpOp::Eq;
  cmp.a = 0;
  cmp.b = 1;
  pir::Inst one = zero;
  one.result = 3;
  one.c.bits = {1, 0};
  b0.insts = {zero, cmp, one};
  b0.term.kind = pir::Term::CondBr;
  b0.term.v = 2;
  b0.term.t = {1, {}};
  b0.term.f = {0, {1}};  // back to the entry block
  pir::Block b1;
  b1.term.kind = pir::Term::Ret;
  b1.term.v = 1;
  f.blocks = {b0, b1};
  m.funcs = {f};
  m.has_entry = false;
  return m;
}

// fn main() -> u32 = count(3): a program whose callee loops back to its
// entry block, for the lowering.
static pir::Module programWithLoopToEntry() {
  pir::Module m = loopToEntry();
  pir::Func mainF;
  mainF.name = "main";
  mainF.ret = intTy(pir::IntTy::U32);
  mainF.values = {intTy(pir::IntTy::U32), intTy(pir::IntTy::U32)};
  pir::Block b;
  pir::Inst three;
  three.has_result = true;
  three.result = 0;
  three.op = pir::Op::Const;
  three.c.kind = pir::Const::Int;
  three.c.ity = pir::IntTy::U32;
  three.c.bits = {3, 0};
  pir::Inst call;
  call.has_result = true;
  call.result = 1;
  call.op = pir::Op::Call;
  call.a = 0;
  call.args = {0};
  b.insts = {three, call};
  b.term.kind = pir::Term::Ret;
  b.term.v = 1;
  mainF.blocks = {b};
  m.funcs.push_back(mainF);
  m.has_entry = true;
  m.entry = 1;
  return m;
}

int main() {
  mlir::MLIRContext ctx;
  pg::registerDialects(ctx);
  // Encodes with the C++ writer, which only writes unverified PIRB.
  auto encode = [](const pir::Module &m) {
    std::vector<std::uint8_t> b;
    std::string e;
    if (!pir::encodeUnverified(m, b, e)) {
      std::fprintf(stderr, "FAILED: encodeUnverified: %s\n", e.c_str());
      ++failures;
    }
    return b;
  };

  // The C++ writer cannot certify its own output (review of PR #3): it
  // refuses a module claiming to be verified (or with reserved bits, or a
  // minor version it does not write), and what it does write is refused by
  // the C++ reader until `pegasus pirb-verify` certifies it.
  pir::Module m = loopToEntry();
  {
    std::vector<std::uint8_t> b{1, 2, 3};
    std::string e;
    for (pir::u64 flags : {pir::kFlagVerified, pir::u64{2}, pir::u64{3}, ~pir::u64{0}}) {
      pir::Module claimed = m;
      claimed.flags = flags;
      CHECK(!pir::encodeUnverified(claimed, b, e) && b.empty() &&
                e.find("only writes unverified files") != std::string::npos,
            "the writer refuses a module whose flags are not 0");
    }
    pir::Module future = m;
    future.minor = pir::kPirbMinor + 1;
    CHECK(!pir::encodeUnverified(future, b, e) && e.find("minor version 4 is not supported") != std::string::npos,
          "the writer refuses a minor version it does not write");
    pir::Module old = m;
    old.minor = 0;
    CHECK(pir::encodeUnverified(old, b, e) && b[6] == 0, "a 1.0 module stays 1.0");
    pir::Inst len;
    len.op = pir::Op::Un;
    len.uop = pir::UnOp::Len;
    old.funcs[0].blocks[0].insts.push_back(len);
    CHECK(!pir::encodeUnverified(old, b, e) && e.find("needs PIRB 1.1") != std::string::npos, "and cannot use len");
    old.minor = 1;
    CHECK(pir::encodeUnverified(old, b, e), "a 1.1 module can");
    old.funcs[0].blocks[0].insts.back().op = pir::Op::Conv;
    old.funcs[0].blocks[0].insts.back().to = intTy(pir::IntTy::U32);
    CHECK(!pir::encodeUnverified(old, b, e) && e.find("needs PIRB 1.2") != std::string::npos, "but not conv");
    old.minor = 2;
    old.funcs[0].blocks[0].insts.back().op = pir::Op::Print;
    CHECK(!pir::encodeUnverified(old, b, e) && e.find("needs PIRB 1.3") != std::string::npos, "nor may 1.2 print");
    CHECK(pir::encodeUnverified(m, b, e) && b.size() > 9 && b[8] == 0, "an unverified module encodes with flags 0");
    CHECK(b[4] == pir::kPirbMajor && b[5] == 0 && b[6] == pir::kPirbMinor && b[7] == 0, "header is 1.3");
    bool refused = false;
    try {
      pir::decode(b.data(), b.size());
    } catch (const std::exception &x) {
      refused = std::string(x.what()).find("not marked verified") != std::string::npos;
    }
    CHECK(refused, "the C++ reader refuses the writer's output");
  }

  auto mod = pg::importModule(ctx, m);
  CHECK(mlir::succeeded(mlir::verify(*mod)), "loop to the entry block imports and verifies");
  std::string text;
  llvm::raw_string_ostream os(text);
  mod->print(os);
  os.flush();
  CHECK(text.find("pg.entry_trampoline") != std::string::npos, "a trampoline entry block was added");
  pir::Module back;
  std::string err;
  CHECK(pg::exportModule(*mod, back, err), "export succeeds");
  CHECK(back.flags == pir::kFlagUnverified, "export never stamps the verified flag");
  pir::Module expectedModule = m;
  const auto expected = encode(expectedModule);
  CHECK(encode(back) == expected, "export drops the trampoline: PIRB identical (unverified)");
  auto reparsed = mlir::parseSourceString<mlir::ModuleOp>(text, &ctx);
  CHECK(reparsed && mlir::succeeded(mlir::verify(*reparsed)), "printed module reparses and verifies");
  pir::Module back2;
  CHECK(reparsed && pg::exportModule(*reparsed, back2, err) && encode(back2) == expected,
        "reparsed module exports identically");

  // Export refuses modules that are not Pegasus modules.
  auto foreign = mlir::parseSourceString<mlir::ModuleOp>("module { func.func private @g() -> i32 }", &ctx);
  CHECK(foreign && mlir::succeeded(mlir::verify(*foreign)), "the foreign module parses");
  pir::Module out;
  CHECK(foreign && !pg::exportModule(*foreign, out, err), "a non-Pegasus module is refused");
  CHECK(err.find("missing module attribute pg.pirb_minor") != std::string::npos, "with a reason");

  // Malformed or edited modules (review of PR #3): each parses and passes
  // mlir::verify, and export must fail closed with the named reason.
  const std::string base =
      "module attributes {pg.pirb_minor = 0 : i64, pg.structs = STRUCTS, pg.enums = [], pg.entry = @\"f0.main\"} {\n"
      "  func.func @\"f0.main\"() -> !pg.int<i32> attributes {pg.name = \"main\", pg.block_params = BPARAMS} {\n"
      "    ENTRY"
      "    %c = \"pg.const\"() <{value = 7 : i128}> {pg.v = VID : i64} : () -> !pg.int<i32>\n"
      "    \"pg.ret\"(%c) : (!pg.int<i32>) -> ()\n"
      "  }\n"
      "}\n";
  auto variant = [&](std::initializer_list<std::pair<std::string, std::string>> subs) {
    std::string t = base;
    std::map<std::string, std::string> v = {{"STRUCTS", "[]"}, {"BPARAMS", "[array<i64>]"}, {"ENTRY", ""}, {"VID", "0"}};
    for (auto &kv : subs) v[kv.first] = kv.second;
    for (auto &kv : v)
      for (size_t at; (at = t.find(kv.first)) != std::string::npos;) t.replace(at, kv.first.size(), kv.second);
    return t;
  };
  auto expectExport = [&](const std::string &text, const char *needle, const char *what) {
    auto m2 = mlir::parseSourceString<mlir::ModuleOp>(text, &ctx);
    if (!m2 || mlir::failed(mlir::verify(*m2))) {
      std::fprintf(stderr, "FAILED: %s (test module does not parse/verify)\n", what);
      ++failures;
      return;
    }
    pir::Module out2;
    std::string e2;
    bool ok = pg::exportModule(*m2, out2, e2);
    if (!needle) {
      CHECK(ok, what);
      return;
    }
    if (ok || e2.find(needle) == std::string::npos) {
      std::fprintf(stderr, "FAILED: %s (export %s: '%s')\n", what, ok ? "succeeded" : "failed", e2.c_str());
      ++failures;
    }
  };
  expectExport(variant({}), nullptr, "the baseline module exports");
  // Finding 1: module metadata.
  expectExport(variant({{"STRUCTS", "[5 : i64]"}}), "malformed pg.structs[0]", "a struct entry that is not a dictionary");
  expectExport(variant({{"STRUCTS", "[{name = \"S\", field_names = [\"a\", \"b\"], field_types = [!pg.int<i32>]}]"}}),
               "differ in length", "field names and types of different lengths");
  expectExport(variant({{"STRUCTS", "[{name = \"S\", field_names = [\"a\"]}]"}}), "missing pg.structs[0].field_types",
               "a struct without field types");
  expectExport(variant({{"STRUCTS", "[{name = \"S\", field_names = [\"a\"], field_types = [3 : i64]}]"}}),
               "malformed pg.structs[0].field_types", "a field type that is not a type");
  {
    std::string t = variant({});
    t.replace(t.find("pg.pirb_minor = 0 : i64"), 23, "pg.pirb_minor = \"one\"");
    expectExport(t, "malformed module attribute pg.pirb_minor", "a non-integer pg.pirb_minor");
    t = variant({});
    t.replace(t.find("pg.pirb_minor = 0 : i64"), 23, "pg.pirb_minor = 70000 : i64");
    expectExport(t, "is not a supported PIRB minor version", "pg.pirb_minor beyond 16 bits");
    t = variant({});
    t.replace(t.find("pg.pirb_minor = 0 : i64"), 23, "pg.pirb_minor = 4 : i64");
    expectExport(t, "pg.pirb_minor 4 is not a supported PIRB minor version", "pg.pirb_minor 4 (no reader accepts it)");
    t = variant({});
    const std::string entryAttr = "pg.entry = @\"f0.main\"";
    t.replace(t.find(entryAttr), entryAttr.size(), "pg.entry = 5 : i64");
    expectExport(t, "malformed module attribute pg.entry", "a pg.entry that is not a symbol");
  }
  expectExport(variant({{"BPARAMS", "[[1, 2]]"}}), "pg.block_params entry", "a malformed pg.block_params entry");
  expectExport(
      "module attributes {pg.pirb_minor = 0 : i64, pg.structs = [], pg.enums = []} {\n"
      "  func.func @\"f0.f\"(%z: !pg.struct<4>) -> !pg.int<i32> attributes {pg.name = \"f\","
      " pg.block_params = [array<i64: 0>]} {\n"
      "    %c = \"pg.const\"() <{value = 7 : i128}> {pg.v = 1 : i64} : () -> !pg.int<i32>\n"
      "    \"pg.ret\"(%c) : (!pg.int<i32>) -> ()\n"
      "  }\n"
      "}\n",
      "has no definition in pg.structs", "a struct type id beyond pg.structs");
  // Finding 2: identifiers that do not fit in 32 bits.
  expectExport(variant({{"VID", "4294967296"}}), "is not a 32-bit id", "pg.v = 2^32 (would narrow to 0)");
  expectExport(variant({{"VID", "-1"}}), "is not a 32-bit id", "a negative pg.v");
  {
    // pg.v is unconstrained by ODS: a wider attribute must be refused, not
    // read with getInt() (review of PR #3).
    std::string t = variant({});
    const std::string v = "{pg.v = 0 : i64}";
    t.replace(t.find(v), v.size(), "{pg.v = 0 : i128}");
    expectExport(t, "pg.v must be an i64 attribute", "an i128 pg.v");
    t = variant({});
    t.replace(t.find(v), v.size(), "{pg.v = 18446744073709551616 : i128}");
    expectExport(t, "pg.v must be an i64 attribute", "an i128 pg.v beyond 64 bits");
  }
  // Finding 3: the entry trampoline must be exactly the importer's.
  const std::string tramp =
      "module attributes {pg.pirb_minor = 0 : i64, pg.structs = [], pg.enums = []} {\n"
      "  func.func @\"f0.f\"(%a: !pg.int<i32>) -> !pg.int<i32> attributes {pg.name = \"f\", pg.entry_trampoline,"
      " pg.block_params = [array<i64: 0>]} {\n"
      "    BODY"
      "  ^bb1(%x: !pg.int<i32>):\n"
      "    \"pg.ret\"(%x) : (!pg.int<i32>) -> ()\n"
      "  }\n"
      "}\n";
  auto trampVariant = [&](const std::string &body) {
    std::string t = tramp;
    t.replace(t.find("BODY"), 4, body);
    return t;
  };
  expectExport(trampVariant("    %s = \"pg.slot\"() : () -> !pg.slot<!pg.int<i32>>\n    \"pg.br\"(%a)[^bb1] : (!pg.int<i32>) -> ()\n"),
               nullptr, "a genuine trampoline exports");
  expectExport(trampVariant("    %k = \"pg.const\"() <{value = 1 : i128}> {pg.v = 9 : i64} : () -> !pg.int<i32>\n"
                            "    \"pg.br\"(%a)[^bb1] : (!pg.int<i32>) -> ()\n"),
               "contains pg.const", "a trampoline with an operation that export would drop");
  expectExport(trampVariant("    %k = \"pg.const\"() <{value = 1 : i128}> {pg.v = 9 : i64} : () -> !pg.int<i32>\n"
                            "    \"pg.br\"(%k)[^bb1] : (!pg.int<i32>) -> ()\n"),
               "not an importer entry trampoline", "a trampoline forwarding something else");

  // Invalid integer and float kinds (review of PR #3): getChecked refuses
  // them. With assertions enabled, MLIR's unchecked get() asserts that the
  // type verifier passes, so such a type cannot exist; without assertions
  // (NDEBUG, the Release configuration) get() does not verify, so the
  // accessors must stay in bounds and export must refuse the module.
  {
    int diags = 0;
    auto emit = [&]() {
      ++diags;
      return mlir::emitError(mlir::UnknownLoc::get(&ctx));
    };
    ctx.getDiagEngine().registerHandler([](mlir::Diagnostic &) { return mlir::success(); });
    CHECK(!pg::IntType::getChecked(emit, &ctx, 12u), "IntType::getChecked refuses kind 12");
    CHECK(!pg::FloatType::getChecked(emit, &ctx, 4u), "FloatType::getChecked refuses kind 4");
    CHECK(pg::IntType::getChecked(emit, &ctx, 11u), "IntType::getChecked accepts usize");
    CHECK(diags == 2, "two diagnostics");
#ifdef NDEBUG
    auto bad = pg::IntType::get(&ctx, 99u);
    CHECK(bad.getBits() == 0 && !bad.isSigned() && bad.getKindName() == "<invalid>", "accessors stay in bounds");
    mlir::OpBuilder b(&ctx);
    auto loc = mlir::UnknownLoc::get(&ctx);
    auto mod2 = mlir::ModuleOp::create(loc);
    mod2->setAttr("pg.pirb_minor", b.getI64IntegerAttr(0));
    mod2->setAttr("pg.structs", b.getArrayAttr({}));
    mod2->setAttr("pg.enums", b.getArrayAttr({}));
    b.setInsertionPointToEnd(mod2.getBody());
    auto fn = b.create<mlir::func::FuncOp>(loc, "f0.ext", b.getFunctionType({bad}, {bad}));
    fn.setPrivate();
    fn->setAttr("pg.name", b.getStringAttr("ext"));
    fn->setAttr("pg.abi", b.getStringAttr("C"));
    pir::Module out3;
    std::string e3;
    CHECK(!pg::exportModule(mod2, out3, e3) && e3.find("invalid integer kind 99") != std::string::npos,
          "export refuses an invalid integer kind");
    auto badf = pg::FloatType::get(&ctx, 7u);
    fn.setType(b.getFunctionType({badf}, {badf}));
    CHECK(!pg::exportModule(mod2, out3, e3) && e3.find("invalid float kind 7") != std::string::npos,
          "export refuses an invalid float kind");
    mod2->erase();
#else
    std::printf("note: assertions enabled; MLIR's get() refuses invalid kinds itself, "
                "unchecked-construction checks skipped\n");
#endif
  }

  // Lowering to LLVM (spec/mlir.md §5) on shapes the corpus does not
  // produce. Each case uses a fresh context, as `pegasus-mlir lower` does.
  {
    mlir::MLIRContext lctx;
    pg::registerDialects(lctx);
    auto lm = pg::importModule(lctx, programWithLoopToEntry());
    CHECK(mlir::succeeded(mlir::verify(*lm)), "the program imports and verifies");
    auto r = pg::lowerToLLVM(*lm);
    CHECK(r.status == pg::LowerStatus::Ok, "a callee looping to its entry block lowers");
    CHECK(mlir::succeeded(mlir::verify(*lm)), "the lowered module verifies");
    std::string ir, terr;
    CHECK(pg::translateToLLVMIR(*lm, ir, terr), "the lowered module translates to LLVM IR");
    CHECK(ir.find("define i32 @main()") != std::string::npos, "with the C entry point");
    CHECK(ir.find("@pg_rt_run") != std::string::npos, "running on the runtime's thread");
    CHECK(ir.find("stack overflow (call depth limit reached)") == std::string::npos,
          "without a depth check: nothing here recurses");
    CHECK(ir.find("@pg.check(") != std::string::npos, "run-time checks go through pg.check");
  }
  {
    mlir::MLIRContext lctx;
    pg::registerDialects(lctx);
    pir::Module m = programWithLoopToEntry();
    m.has_entry = false;
    auto lm = pg::importModule(lctx, m);
    auto r = pg::lowerToLLVM(*lm);
    CHECK(r.status == pg::LowerStatus::NoEntry, "a module without an entry is refused");
  }
  {
    // An unsupported operation in a block no path reaches is still refused,
    // as by the direct emitter (which emits unreachable blocks).
    mlir::MLIRContext lctx;
    pg::registerDialects(lctx);
    pir::Module m = programWithLoopToEntry();
    pir::Func &mf = m.funcs[1];
    auto ch = std::make_shared<pir::Type>();
    ch->kind = pir::Type::Float;
    ch->fty = pir::FloatTy::F16;
    mf.values.push_back(ch);
    pir::Block dead;
    pir::Inst c;
    c.has_result = true;
    c.result = 2;
    c.op = pir::Op::Const;
    c.c.kind = pir::Const::Float;
    c.c.fty = pir::FloatTy::F16;
    dead.insts = {c};
    dead.term.kind = pir::Term::Trap;
    dead.term.msg = "never";
    mf.blocks.push_back(dead);
    auto lm = pg::importModule(lctx, m);
    CHECK(mlir::succeeded(mlir::verify(*lm)), "the module with a dead block verifies");
    auto r = pg::lowerToLLVM(*lm);
    CHECK(r.status == pg::LowerStatus::Unsupported && r.message == "`f16` and `bf16`",
          "an unsupported operation in an unreachable block is refused");
  }
  {
    // Only what the entry needs is lowered: an unreachable function outside
    // the native subset does not matter (spec/native.md §2).
    mlir::MLIRContext lctx;
    pg::registerDialects(lctx);
    pir::Module m = programWithLoopToEntry();
    pir::Func ext;
    ext.name = "puts";
    ext.defined = false;
    ext.abi = "C";
    ext.ret = intTy(pir::IntTy::I32);
    m.funcs.push_back(ext);
    auto lm = pg::importModule(lctx, m);
    CHECK(pg::lowerToLLVM(*lm).status == pg::LowerStatus::Ok, "an unreachable extern is ignored");
  }

  // Computing both arms ahead (spec/mlir.md §6): `test` is the condition's
  // operand, `then` the arm taken when its low bit is 0.
  {
    auto fastPaths = [&](const std::string &test, const std::string &then, const std::string &cond = "") {
      std::string src = "llvm.func internal @pg.check(%ok: i1, %msg: !llvm.ptr) { llvm.return }\n"
                        "llvm.func @other(i64) -> i64\n"
                        "llvm.func @f(%n: i64, %y: i64, %msg: !llvm.ptr) -> i64 {\n"
                        "  %zero = llvm.mlir.constant(0 : i64) : i64\n  %one = llvm.mlir.constant(1 : i64) : i64\n"
                        "  %three = llvm.mlir.constant(3 : i64) : i64\n  %max = llvm.mlir.constant(6148914691236517205 : i64) : i64\n"
                        "  llvm.br ^loop(%n, %zero : i64, i64)\n"
                        "^loop(%x: i64, %i: i64):\n  %bit = llvm.and " + test + ", %one : i64\n" +
                        (cond.empty() ? "  %c = llvm.icmp \"eq\" %bit, %zero : i64\n" : cond) +
                        "  llvm.cond_br %c, ^then, ^else\n"
                        "^then:\n  %ok = llvm.icmp \"ule\" %x, %max : i64\n  llvm.call @pg.check(%ok, %msg) : (i1, !llvm.ptr) -> ()\n" +
                        then + "  llvm.br ^next(%t : i64)\n"
                        "^else:\n  %h = llvm.lshr %x, %one : i64\n  llvm.br ^next(%h : i64)\n"
                        "^next(%z: i64):\n  %i2 = llvm.add %i, %one : i64\n  %done = llvm.icmp \"eq\" %z, %one : i64\n"
                        "  llvm.cond_br %done, ^end, ^loop(%z, %i2 : i64, i64)\n^end:\n  llvm.return %i : i64\n}\n";
      mlir::MLIRContext octx;
      octx.loadDialect<mlir::LLVM::LLVMDialect>();
      pg::registerDialects(octx);
      auto om = mlir::parseSourceString<mlir::ModuleOp>(src, &octx);
      CHECK(om, "the optimizer's test module parses");
      if (!om) return -1;
      CHECK(pg::optimize(*om) && mlir::succeeded(mlir::verify(*om)), "it verifies after optimizing");
      int n = 0;
      om->walk([&](mlir::LLVM::CondBrOp br) { n += br.getBranchWeights().has_value(); });
      return n;
    };
    const std::string mul = "  %t = llvm.mul %x, %three : i64\n";
    CHECK(fastPaths("%x", mul) == 1, "a branch on a bit of data computes both arms ahead");
    CHECK(fastPaths("%i", mul) == 0, "but not on the bit of a counter");
    CHECK(fastPaths("%x", mul, "  %c = llvm.icmp \"ult\" %x, %y : i64\n") == 0, "nor on a comparison");
    // `x op c1 pred c2`: only a `c2` the operation can give tests a bit.
    auto bit = [&](const std::string &op, int c1, const std::string &pred, int c2) {
      return fastPaths("%x", mul, "  %k1 = llvm.mlir.constant(" + std::to_string(c1) + " : i64) : i64\n  %k2 = llvm.mlir.constant(" +
                                      std::to_string(c2) + " : i64) : i64\n  %q = llvm." + op + " %x, %k1 : i64\n  %c = llvm.icmp \"" +
                                      pred + "\" %q, %k2 : i64\n");
    };
    CHECK(bit("urem", 2, "eq", 0) == 1 && bit("urem", 2, "ne", 1) == 1, "x % 2 is 0 or 1");
    CHECK(bit("urem", 2, "eq", 7) == 0 && bit("urem", 2, "ne", 2) == 0 && bit("urem", 2, "eq", -1) == 0, "and nothing else");
    CHECK(bit("srem", 2, "eq", 0) == 1 && bit("srem", 2, "eq", 1) == 1 && bit("srem", 2, "eq", -1) == 1, "signed x % 2 is 0, 1 or -1");
    CHECK(bit("srem", 2, "eq", 7) == 0 && bit("srem", 2, "eq", -2) == 0, "and nothing else");
    CHECK(bit("and", 8, "eq", 0) == 1 && bit("and", 8, "ne", 8) == 1, "x & 8 is 0 or 8");
    CHECK(bit("and", 8, "eq", 1) == 0 && bit("and", 8, "ne", 7) == 0, "and nothing else");
    CHECK(bit("and", 6, "eq", 0) == 0 && bit("and", 6, "eq", 6) == 0 && bit("urem", 4, "eq", 0) == 0, "two bits are no single bit");
    CHECK(fastPaths("%x", "  %t = llvm.call @other(%x) : (i64) -> i64\n") == 0, "nor with a call in an arm");
    CHECK(fastPaths("%x", "  %t = llvm.udiv %x, %y : i64\n") == 0, "nor with a division that could trap");
    CHECK(fastPaths("%x", "  %t = llvm.shl %x, %y : i64\n") == 0, "nor with a shift that could be undefined");
    CHECK(fastPaths("%x", "  llvm.store %x, %msg : i64, !llvm.ptr\n  %t = llvm.mul %x, %three : i64\n") == 0, "nor with a write");
  }

  std::printf("mlir unit tests: %d failures\n", failures);
  return failures ? 1 : 0;
}
