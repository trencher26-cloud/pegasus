// expected-error: print takes a string, char, bool, integer, f32 or f64
module attributes {pg.pirb_minor = 3 : i64, pg.structs = [], pg.enums = []} {
  func.func @"f0.f"(%e: !pg.tuple<()>) -> !pg.tuple<()> attributes {pg.name = "f", pg.block_params = [array<i64: 0>]} {
    "pg.print"(%e) : (!pg.tuple<()>) -> ()
    "pg.ret"(%e) : (!pg.tuple<()>) -> ()
  }
}
