// expect-stderr: trap: payload of the wrong variant (compiler bug)
// expect-exit: 101
// Reading the payload of an inactive variant: the frontend never produces
// it, and the verifier does not track tags; the interpreter traps.
module attributes {pg.pirb_minor = 0 : i64, pg.structs = [], pg.enums = [{name = "Opt", variant_names = ["None", "Some"], variant_types = [[], [!pg.int<i32>]]}, {name = "E", variant_names = ["A", "B", "C"], variant_types = [[], [!pg.int<u8>, !pg.bool], [!pg.enum<0>]]}], pg.entry = @"f0.main"} {
  func.func @"f0.main"() -> !pg.int<i32> attributes {pg.name = "main", pg.block_params = [array<i64>]} {
    %0 = "pg.const"() <{value = 5 : i128}> {pg.v = 0 : i64} : () -> !pg.int<i32>
    %1 = "pg.variant"() <{id = 0 : i64, variant = 0 : i64}> {pg.v = 1 : i64} : () -> !pg.enum<0>
    %2 = "pg.variant_field"(%1) <{variant = 1 : i64, index = 0 : i64}> {pg.v = 2 : i64} : (!pg.enum<0>) -> !pg.int<i32>
    "pg.ret"(%2) : (!pg.int<i32>) -> ()
  }
}
