// expect-stdout: (true, false, true, false, true, false, true, false, false)
// expect-exit: 0
// Structural equality of enums, nested enums included. PIR defines it; the
// source language has no `==` on enums yet.
module attributes {pg.pirb_minor = 0 : i64, pg.structs = [], pg.enums = [{name = "Opt", variant_names = ["None", "Some"], variant_types = [[], [!pg.int<i32>]]}, {name = "E", variant_names = ["A", "B", "C"], variant_types = [[], [!pg.int<u8>, !pg.bool], [!pg.enum<0>]]}], pg.entry = @"f0.main"} {
  func.func @"f0.main"() -> !pg.tuple<(!pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool)> attributes {pg.name = "main", pg.block_params = [array<i64>]} {
    %0 = "pg.const"() <{value = 1 : i128}> {pg.v = 0 : i64} : () -> !pg.int<u8>
    %1 = "pg.const"() <{value = 2 : i128}> {pg.v = 1 : i64} : () -> !pg.int<u8>
    %2 = "pg.const"() <{value = true}> {pg.v = 2 : i64} : () -> !pg.bool
    %3 = "pg.const"() <{value = 5 : i128}> {pg.v = 3 : i64} : () -> !pg.int<i32>
    %4 = "pg.const"() <{value = 6 : i128}> {pg.v = 4 : i64} : () -> !pg.int<i32>
    %5 = "pg.variant"() <{id = 0 : i64, variant = 0 : i64}> {pg.v = 5 : i64} : () -> !pg.enum<0>
    %6 = "pg.variant"(%3) <{id = 0 : i64, variant = 1 : i64}> {pg.v = 6 : i64} : (!pg.int<i32>) -> !pg.enum<0>
    %7 = "pg.variant"(%3) <{id = 0 : i64, variant = 1 : i64}> {pg.v = 7 : i64} : (!pg.int<i32>) -> !pg.enum<0>
    %8 = "pg.variant"(%4) <{id = 0 : i64, variant = 1 : i64}> {pg.v = 8 : i64} : (!pg.int<i32>) -> !pg.enum<0>
    %9 = "pg.variant"() <{id = 1 : i64, variant = 0 : i64}> {pg.v = 9 : i64} : () -> !pg.enum<1>
    %10 = "pg.variant"() <{id = 1 : i64, variant = 0 : i64}> {pg.v = 10 : i64} : () -> !pg.enum<1>
    %11 = "pg.variant"(%0, %2) <{id = 1 : i64, variant = 1 : i64}> {pg.v = 11 : i64} : (!pg.int<u8>, !pg.bool) -> !pg.enum<1>
    %12 = "pg.variant"(%0, %2) <{id = 1 : i64, variant = 1 : i64}> {pg.v = 12 : i64} : (!pg.int<u8>, !pg.bool) -> !pg.enum<1>
    %13 = "pg.variant"(%1, %2) <{id = 1 : i64, variant = 1 : i64}> {pg.v = 13 : i64} : (!pg.int<u8>, !pg.bool) -> !pg.enum<1>
    %14 = "pg.variant"(%5) <{id = 1 : i64, variant = 2 : i64}> {pg.v = 14 : i64} : (!pg.enum<0>) -> !pg.enum<1>
    %15 = "pg.variant"(%6) <{id = 1 : i64, variant = 2 : i64}> {pg.v = 15 : i64} : (!pg.enum<0>) -> !pg.enum<1>
    %16 = "pg.variant"(%7) <{id = 1 : i64, variant = 2 : i64}> {pg.v = 16 : i64} : (!pg.enum<0>) -> !pg.enum<1>
    %17 = "pg.variant"(%8) <{id = 1 : i64, variant = 2 : i64}> {pg.v = 17 : i64} : (!pg.enum<0>) -> !pg.enum<1>
    %18 = "pg.cmp"(%9, %10) <{pred = "eq"}> {pg.v = 18 : i64} : (!pg.enum<1>, !pg.enum<1>) -> !pg.bool
    %19 = "pg.cmp"(%9, %11) <{pred = "eq"}> {pg.v = 19 : i64} : (!pg.enum<1>, !pg.enum<1>) -> !pg.bool
    %20 = "pg.cmp"(%11, %12) <{pred = "eq"}> {pg.v = 20 : i64} : (!pg.enum<1>, !pg.enum<1>) -> !pg.bool
    %21 = "pg.cmp"(%11, %13) <{pred = "eq"}> {pg.v = 21 : i64} : (!pg.enum<1>, !pg.enum<1>) -> !pg.bool
    %22 = "pg.cmp"(%11, %13) <{pred = "ne"}> {pg.v = 22 : i64} : (!pg.enum<1>, !pg.enum<1>) -> !pg.bool
    %23 = "pg.cmp"(%14, %15) <{pred = "eq"}> {pg.v = 23 : i64} : (!pg.enum<1>, !pg.enum<1>) -> !pg.bool
    %24 = "pg.cmp"(%15, %16) <{pred = "eq"}> {pg.v = 24 : i64} : (!pg.enum<1>, !pg.enum<1>) -> !pg.bool
    %25 = "pg.cmp"(%15, %17) <{pred = "eq"}> {pg.v = 25 : i64} : (!pg.enum<1>, !pg.enum<1>) -> !pg.bool
    %26 = "pg.cmp"(%15, %16) <{pred = "ne"}> {pg.v = 26 : i64} : (!pg.enum<1>, !pg.enum<1>) -> !pg.bool
    %27 = "pg.tuple"(%18, %19, %20, %21, %22, %23, %24, %25, %26) {pg.v = 27 : i64} : (!pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool) -> !pg.tuple<(!pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool)>
    "pg.ret"(%27) : (!pg.tuple<(!pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool, !pg.bool)>) -> ()
  }
}
