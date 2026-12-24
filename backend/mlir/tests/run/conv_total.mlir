// expect-stdout: (127, -128, 0, 0, 18446744073709551615, 0, -170141183460469231731687303715884105728, 340282366920938463463374607431768211455, 0, inf, 44, 340282366920938463463374607431768211455, -56, inf)
// expect-exit: 0
// `conv` has a result for every value: integers wrap, floats are clamped or go
// to infinity. The source language only converts values that fit.
module attributes {pg.pirb_minor = 2 : i64, pg.structs = [], pg.enums = [], pg.entry = @"f0.main"} {
  func.func @"f0.main"() -> !pg.tuple<(!pg.int<i8>, !pg.int<i8>, !pg.int<u8>, !pg.int<i64>, !pg.int<u64>, !pg.int<i128>, !pg.int<i128>, !pg.int<u128>, !pg.int<u128>, !pg.float<f32>, !pg.int<u8>, !pg.int<u128>, !pg.int<i8>, !pg.float<f32>)> attributes {pg.name = "main", pg.block_params = [array<i64>]} {
    %0 = "pg.const"() <{value = 9094988921128908188 : i64}> {pg.v = 0 : i64} : () -> !pg.float<f64>
    %1 = "pg.const"() <{value = -128383115725867620 : i64}> {pg.v = 1 : i64} : () -> !pg.float<f64>
    %2 = "pg.const"() <{value = -4605493568939753472 : i64}> {pg.v = 2 : i64} : () -> !pg.float<f64>
    %3 = "pg.const"() <{value = 9221120237041090560 : i64}> {pg.v = 3 : i64} : () -> !pg.float<f64>
    %4 = "pg.const"() <{value = 9218868437227405312 : i64}> {pg.v = 4 : i64} : () -> !pg.float<f64>
    %5 = "pg.const"() <{value = 9221120237041090560 : i64}> {pg.v = 5 : i64} : () -> !pg.float<f64>
    %6 = "pg.const"() <{value = -128383115725867620 : i64}> {pg.v = 6 : i64} : () -> !pg.float<f64>
    %7 = "pg.const"() <{value = 9094988921128908188 : i64}> {pg.v = 7 : i64} : () -> !pg.float<f64>
    %8 = "pg.const"() <{value = -4616189618054758400 : i64}> {pg.v = 8 : i64} : () -> !pg.float<f64>
    %9 = "pg.const"() <{value = 9094988921128908188 : i64}> {pg.v = 9 : i64} : () -> !pg.float<f64>
    %10 = "pg.const"() <{value = 300 : i128}> {pg.v = 10 : i64} : () -> !pg.int<i64>
    %11 = "pg.const"() <{value = 18446744073709551615 : i128}> {pg.v = 11 : i64} : () -> !pg.int<i64>
    %12 = "pg.const"() <{value = 200 : i128}> {pg.v = 12 : i64} : () -> !pg.int<u8>
    %13 = "pg.const"() <{value = -1 : i128}> {pg.v = 13 : i64} : () -> !pg.int<u128>
    %14 = "pg.conv"(%0) {pg.v = 14 : i64} : (!pg.float<f64>) -> !pg.int<i8>
    %15 = "pg.conv"(%1) {pg.v = 15 : i64} : (!pg.float<f64>) -> !pg.int<i8>
    %16 = "pg.conv"(%2) {pg.v = 16 : i64} : (!pg.float<f64>) -> !pg.int<u8>
    %17 = "pg.conv"(%3) {pg.v = 17 : i64} : (!pg.float<f64>) -> !pg.int<i64>
    %18 = "pg.conv"(%4) {pg.v = 18 : i64} : (!pg.float<f64>) -> !pg.int<u64>
    %19 = "pg.conv"(%5) {pg.v = 19 : i64} : (!pg.float<f64>) -> !pg.int<i128>
    %20 = "pg.conv"(%6) {pg.v = 20 : i64} : (!pg.float<f64>) -> !pg.int<i128>
    %21 = "pg.conv"(%7) {pg.v = 21 : i64} : (!pg.float<f64>) -> !pg.int<u128>
    %22 = "pg.conv"(%8) {pg.v = 22 : i64} : (!pg.float<f64>) -> !pg.int<u128>
    %23 = "pg.conv"(%9) {pg.v = 23 : i64} : (!pg.float<f64>) -> !pg.float<f32>
    %24 = "pg.conv"(%10) {pg.v = 24 : i64} : (!pg.int<i64>) -> !pg.int<u8>
    %25 = "pg.conv"(%11) {pg.v = 25 : i64} : (!pg.int<i64>) -> !pg.int<u128>
    %26 = "pg.conv"(%12) {pg.v = 26 : i64} : (!pg.int<u8>) -> !pg.int<i8>
    %27 = "pg.conv"(%13) {pg.v = 27 : i64} : (!pg.int<u128>) -> !pg.float<f32>
    %28 = "pg.tuple"(%14, %15, %16, %17, %18, %19, %20, %21, %22, %23, %24, %25, %26, %27) {pg.v = 28 : i64} : (!pg.int<i8>, !pg.int<i8>, !pg.int<u8>, !pg.int<i64>, !pg.int<u64>, !pg.int<i128>, !pg.int<i128>, !pg.int<u128>, !pg.int<u128>, !pg.float<f32>, !pg.int<u8>, !pg.int<u128>, !pg.int<i8>, !pg.float<f32>) -> !pg.tuple<(!pg.int<i8>, !pg.int<i8>, !pg.int<u8>, !pg.int<i64>, !pg.int<u64>, !pg.int<i128>, !pg.int<i128>, !pg.int<u128>, !pg.int<u128>, !pg.float<f32>, !pg.int<u8>, !pg.int<u128>, !pg.int<i8>, !pg.float<f32>)>
    "pg.ret"(%28) : (!pg.tuple<(!pg.int<i8>, !pg.int<i8>, !pg.int<u8>, !pg.int<i64>, !pg.int<u64>, !pg.int<i128>, !pg.int<i128>, !pg.int<u128>, !pg.int<u128>, !pg.float<f32>, !pg.int<u8>, !pg.int<u128>, !pg.int<i8>, !pg.float<f32>)>) -> ()
  }
}
