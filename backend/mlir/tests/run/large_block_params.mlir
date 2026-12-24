// expect-stdout: (472, 472, 1992, false, true)
// expect-exit: 0
// Large values as block parameters (spec/native.md §3): a loop that shifts its
// two array parameters, bb1(q, r), so that each needs the other's old value;
// and a conditional branch to one block with a different array on each side.
module attributes {pg.entry = @f0.main, pg.enums = [], pg.pirb_minor = 0 : i64, pg.structs = []} {
  func.func @f0.main() -> !pg.tuple<(!pg.int<i32>, !pg.int<i32>, !pg.int<i32>, !pg.bool, !pg.bool)> attributes {pg.block_params = [array<i64>, array<i64: 6, 7, 8>, array<i64>, array<i64>, array<i64: 18>], pg.name = "main"} {
    %one = "pg.const"() <{value = 1 : i128}> {pg.v = 0 : i64} : () -> !pg.int<i32>
    %two = "pg.const"() <{value = 2 : i128}> {pg.v = 1 : i64} : () -> !pg.int<i32>
    %a = "pg.repeat"(%one) <{count = 20 : i64}> {pg.v = 2 : i64} : (!pg.int<i32>) -> !pg.array<20 x !pg.int<i32>>
    %b = "pg.repeat"(%two) <{count = 20 : i64}> {pg.v = 3 : i64} : (!pg.int<i32>) -> !pg.array<20 x !pg.int<i32>>
    %n = "pg.const"() <{value = 5 : i128}> {pg.v = 4 : i64} : () -> !pg.int<i32>
    %ix = "pg.const"() <{value = 7 : i128}> {pg.v = 5 : i64} : () -> !pg.int<usize>
    "pg.br"(%a, %b, %n)[^bb1] : (!pg.array<20 x !pg.int<i32>>, !pg.array<20 x !pg.int<i32>>, !pg.int<i32>) -> ()
  ^bb1(%p: !pg.array<20 x !pg.int<i32>>, %q: !pg.array<20 x !pg.int<i32>>, %k: !pg.int<i32>):
    %zero = "pg.const"() <{value = 0 : i128}> {pg.v = 9 : i64} : () -> !pg.int<i32>
    %more = "pg.cmp"(%k, %zero) <{pred = "gt"}> {pg.v = 10 : i64} : (!pg.int<i32>, !pg.int<i32>) -> !pg.bool
    "pg.cond_br"(%more)[^bb2, ^bb3] <{operandSegmentSizes = array<i32: 1, 0, 0>}> : (!pg.bool) -> ()
  ^bb2:
    %x = "pg.extract_index"(%p, %ix) {pg.v = 11 : i64} : (!pg.array<20 x !pg.int<i32>>, !pg.int<usize>) -> !pg.int<i32>
    %y = "pg.extract_index"(%q, %ix) {pg.v = 12 : i64} : (!pg.array<20 x !pg.int<i32>>, !pg.int<usize>) -> !pg.int<i32>
    %ten = "pg.const"() <{value = 10 : i128}> {pg.v = 13 : i64} : () -> !pg.int<i32>
    %m = "pg.bin"(%x, %ten) <{kind = "mul", ov = "trap"}> {pg.v = 14 : i64} : (!pg.int<i32>, !pg.int<i32>) -> !pg.int<i32>
    %s = "pg.bin"(%m, %y) <{kind = "add", ov = "trap"}> {pg.v = 15 : i64} : (!pg.int<i32>, !pg.int<i32>) -> !pg.int<i32>
    %r = "pg.repeat"(%s) <{count = 20 : i64}> {pg.v = 16 : i64} : (!pg.int<i32>) -> !pg.array<20 x !pg.int<i32>>
    %k1 = "pg.bin"(%k, %one) <{kind = "sub", ov = "trap"}> {pg.v = 17 : i64} : (!pg.int<i32>, !pg.int<i32>) -> !pg.int<i32>
    "pg.br"(%q, %r, %k1)[^bb1] : (!pg.array<20 x !pg.int<i32>>, !pg.array<20 x !pg.int<i32>>, !pg.int<i32>) -> ()
  ^bb3:
    %done = "pg.cmp"(%k, %zero) <{pred = "eq"}> {pg.v = 19 : i64} : (!pg.int<i32>, !pg.int<i32>) -> !pg.bool
    "pg.cond_br"(%done, %p, %q)[^bb4, ^bb4] <{operandSegmentSizes = array<i32: 1, 1, 1>}> : (!pg.bool, !pg.array<20 x !pg.int<i32>>, !pg.array<20 x !pg.int<i32>>) -> ()
  ^bb4(%z: !pg.array<20 x !pg.int<i32>>):
    %e0 = "pg.extract_index"(%z, %ix) {pg.v = 20 : i64} : (!pg.array<20 x !pg.int<i32>>, !pg.int<usize>) -> !pg.int<i32>
    %e1 = "pg.extract_index"(%p, %ix) {pg.v = 21 : i64} : (!pg.array<20 x !pg.int<i32>>, !pg.int<usize>) -> !pg.int<i32>
    %e2 = "pg.extract_index"(%q, %ix) {pg.v = 22 : i64} : (!pg.array<20 x !pg.int<i32>>, !pg.int<usize>) -> !pg.int<i32>
    %e3 = "pg.cmp"(%p, %q) <{pred = "eq"}> {pg.v = 23 : i64} : (!pg.array<20 x !pg.int<i32>>, !pg.array<20 x !pg.int<i32>>) -> !pg.bool
    %e4 = "pg.cmp"(%z, %p) <{pred = "eq"}> {pg.v = 24 : i64} : (!pg.array<20 x !pg.int<i32>>, !pg.array<20 x !pg.int<i32>>) -> !pg.bool
    %t = "pg.tuple"(%e0, %e1, %e2, %e3, %e4) {pg.v = 25 : i64} : (!pg.int<i32>, !pg.int<i32>, !pg.int<i32>, !pg.bool, !pg.bool) -> !pg.tuple<(!pg.int<i32>, !pg.int<i32>, !pg.int<i32>, !pg.bool, !pg.bool)>
    "pg.ret"(%t) : (!pg.tuple<(!pg.int<i32>, !pg.int<i32>, !pg.int<i32>, !pg.bool, !pg.bool)>) -> ()
  }
}
