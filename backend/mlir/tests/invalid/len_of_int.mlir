// expected-error: len takes a string and gives a usize
module attributes {pg.pirb_minor = 1 : i64, pg.structs = [], pg.enums = []} {
  func.func @"f0.f"(%e: !pg.int<i64>) -> !pg.int<usize> attributes {pg.name = "f", pg.block_params = [array<i64: 0>]} {
    %t = "pg.un"(%e) {kind = "len", pg.v = 1 : i64} : (!pg.int<i64>) -> !pg.int<usize>
    "pg.ret"(%t) : (!pg.int<usize>) -> ()
  }
}
