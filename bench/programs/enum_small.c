#include <stdint.h>
#include <stdio.h>
enum { PUSH, ADD, MUL, XOR, DEC, JMP };
typedef struct { uint32_t tag; union { int64_t v; size_t to; }; } Op;
static __attribute__((noinline)) int64_t run(const Op *code, int64_t n) {
  uint64_t acc = 1; int64_t left = n;
  for (size_t pc = 0; pc < 8; ++pc) switch (code[pc].tag) {
    case PUSH: acc += code[pc].v; break;
    case ADD: acc += left; break;
    case MUL: acc *= 31; break;
    case XOR: acc ^= code[pc].v; break;
    case DEC: --left; break;
    case JMP: if (left > 0) pc = code[pc].to; break;
  }
  return acc;
}
int main(void) {
  Op c[8] = {{PUSH, {7}}, {PUSH, {1}}, {MUL, {0}}, {XOR, {255}}, {ADD, {0}}, {DEC, {0}}, {JMP, {0}}, {PUSH, {0}}};
  printf("%lld\n", (long long)run(c, 40000000));
}
