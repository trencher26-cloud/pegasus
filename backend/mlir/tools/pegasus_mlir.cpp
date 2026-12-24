// pegasus-mlir: PIRB <-> Pegasus MLIR dialect (spec/mlir.md).
//
//   pegasus-mlir import <in.pirb> [out.mlir]   import, verify, print
//   pegasus-mlir export <in.mlir> <out.pirb>   parse, verify, export as
//       UNVERIFIED PIRB (flags 0): only the Rust PIR verifier may mark PIRB
//       verified; certify it with `pegasus pirb-verify` (spec/pir-bridge.md
//       §2.3) before any backend will read it
//   pegasus-mlir verify <in.mlir>              parse and verify (structure)
//   pegasus-mlir roundtrip <in.pirb>           import, verify, print, parse,
//       verify, print again (identical text), export both modules (each
//       byte-identical to the input PIRB apart from the verified flag)
//   pegasus-mlir lower <in.pirb> <out.ll>      the MLIR native path
//       (spec/mlir.md §5): import verified PIRB, lower pg to the LLVM
//       dialect, translate to LLVM IR; a drop-in for `pegasus-native`.
//       With PEGASUS_MLIR_DUMP set, the lowered LLVM-dialect module is
//       printed to standard error before translation (a debugging aid).
//
// Exit status: 0 ok, 1 verification or round-trip failure (for `lower`:
// outside the native subset, "not supported by the native backend yet"),
// 2 usage or I/O, 3 malformed PIRB, 4 internal lowering failure.
#include "pegasus/mlir/Bridge.h"
#include "pegasus/mlir/Lowering.h"
#include "pegasus/mlir/PegasusDialect.h"
#include "pirb.hpp"
#include "pirb_write.hpp"

#include "mlir/IR/Verifier.h"
#include "mlir/Parser/Parser.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

bool slurp(const char *path, std::string &out) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return false;
  out.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
  return true;
}

std::string print(mlir::ModuleOp m) {
  std::string s;
  llvm::raw_string_ostream os(s);
  m.print(os);
  os.flush();
  return s;
}

int fail(const std::string &msg, int code = 1) {
  std::fprintf(stderr, "error: %s\n", msg.c_str());
  return code;
}

}  // namespace

int main(int argc, char **argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: pegasus-mlir (import|export|verify|roundtrip|lower) <in> [out]\n");
    return 2;
  }
  std::string cmd = argv[1], data;
  if (!slurp(argv[2], data)) return fail(std::string("cannot read ") + argv[2], 2);
  mlir::MLIRContext ctx;
  pegasus::pg::registerDialects(ctx);

  if (cmd == "verify" || cmd == "export") {
    auto mod = mlir::parseSourceString<mlir::ModuleOp>(data, &ctx);
    if (!mod || mlir::failed(mlir::verify(*mod))) return fail("the module does not parse or verify");
    if (cmd == "verify") return 0;
    if (argc != 4) return fail("export needs an output path", 2);
    pegasus::pir::Module out;
    std::string err;
    if (!pegasus::pg::exportModule(*mod, out, err)) return fail("export: " + err);
    std::vector<std::uint8_t> bytes;
    if (!pegasus::pir::encodeUnverified(out, bytes, err)) return fail("export: " + err);
    std::ofstream o(argv[3], std::ios::binary);
    o.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    if (!o) return fail(std::string("cannot write ") + argv[3], 2);
    std::fprintf(stderr, "wrote unverified PIRB %s; certify it with `pegasus pirb-verify`\n", argv[3]);
    return 0;
  }

  std::vector<std::uint8_t> bytes(data.begin(), data.end());
  pegasus::pir::Module pm;
  try {
    pm = pegasus::pir::decode(bytes.data(), bytes.size());
  } catch (const std::exception &e) {
    return fail(std::string("malformed PIRB: ") + e.what(), 3);
  }
  auto mod = pegasus::pg::importModule(ctx, pm);
  if (mlir::failed(mlir::verify(*mod))) return fail("the imported module does not verify");

  if (cmd == "lower") {
    if (argc != 4) return fail("lower needs an output path", 2);
    using pegasus::pg::LowerStatus;
    auto r = pegasus::pg::lowerToLLVM(*mod);
    switch (r.status) {
    case LowerStatus::Ok: break;
    case LowerStatus::NoEntry: return fail(r.message, 2);
    case LowerStatus::Unsupported: return fail("not supported by the native backend yet: " + r.message, 1);
    case LowerStatus::Inconsistent: return fail("malformed PIRB: " + r.message, 3);
    case LowerStatus::Failed: return fail("internal error in the MLIR lowering: " + r.message, 4);
    }
    if (mlir::failed(mlir::verify(*mod))) return fail("internal error: the lowered module does not verify", 4);
    // PEGASUS_MLIR_OPT=0 leaves out our own optimizations (spec/mlir.md §6).
    const char *opt = std::getenv("PEGASUS_MLIR_OPT");
    if (!(opt && std::string(opt) == "0") && (!pegasus::pg::optimize(*mod) || mlir::failed(mlir::verify(*mod))))
      return fail("internal error: optimizing the lowered module failed", 4);
    std::string ir, err;
    if (std::getenv("PEGASUS_MLIR_DUMP")) mod->print(llvm::errs());
    if (!pegasus::pg::translateToLLVMIR(*mod, ir, err)) return fail("internal error: " + err, 4);
    std::ofstream o(argv[3], std::ios::binary);
    o << ir;
    return o ? 0 : fail(std::string("cannot write ") + argv[3], 2);
  }

  std::string text = print(*mod);

  if (cmd == "import") {
    if (argc == 4) {
      std::ofstream o(argv[3], std::ios::binary);
      o << text;
      return o ? 0 : fail(std::string("cannot write ") + argv[3], 2);
    }
    std::fwrite(text.data(), 1, text.size(), stdout);
    return 0;
  }
  if (cmd != "roundtrip") return fail("unknown command " + cmd, 2);

  // Export writes the module unverified; compare with the input re-encoded
  // that way (tools/mlir_roundtrip.py then certifies the export with the Rust
  // verifier and compares with the input exactly).
  std::string err;
  auto encode = [&](const pegasus::pir::Module &m, const char *what) {
    std::vector<std::uint8_t> b;
    if (!pegasus::pir::encodeUnverified(m, b, err)) {
      std::fprintf(stderr, "error: %s: %s\n", what, err.c_str());
      std::exit(1);
    }
    return b;
  };
  pegasus::pir::Module unverified = pm;
  unverified.flags = pegasus::pir::kFlagUnverified;
  const auto expected = encode(unverified, "re-encoding the input");
  pegasus::pir::Module back;
  if (!pegasus::pg::exportModule(*mod, back, err)) return fail("export of the imported module: " + err);
  if (encode(back, "export of the imported module") != expected)
    return fail("export of the imported module differs from the input PIRB");
  auto reparsed = mlir::parseSourceString<mlir::ModuleOp>(text, &ctx);
  if (!reparsed || mlir::failed(mlir::verify(*reparsed))) return fail("the printed module does not parse or verify");
  if (print(*reparsed) != text) return fail("printing the reparsed module gives different text");
  pegasus::pir::Module back2;
  if (!pegasus::pg::exportModule(*reparsed, back2, err)) return fail("export of the reparsed module: " + err);
  if (encode(back2, "export of the reparsed module") != expected) return fail("export of the reparsed module differs from the input PIRB");
  std::printf("roundtrip ok: %zu functions, %zu bytes of MLIR, PIRB identical (unverified)\n", pm.funcs.size(),
              text.size());
  return 0;
}
