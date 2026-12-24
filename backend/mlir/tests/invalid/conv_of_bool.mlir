// expected-error: conv is defined on integers, f32 and f64
module attributes {pg.pirb_minor = 2 : i64, pg.structs = [], pg.enums = []} {
  func.func @"f0.f"(%e: !pg.bool) -> !pg.int<i64> attributes {pg.name = "f", pg.block_params = [array<i64: 0>]} {
    %t = "pg.conv"(%e) {pg.v = 1 : i64} : (!pg.bool) -> !pg.int<i64>
    "pg.ret"(%t) : (!pg.int<i64>) -> ()
  }
}
