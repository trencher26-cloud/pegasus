#include <stdint.h>
#include <stdio.h>
typedef struct { uint32_t tag; int64_t x[8]; } Cell; /* one payload, shared by all variants */
static __attribute__((noinline)) void next(Cell *o, const Cell *c, int64_t k) {
  Cell r; r.tag = (c->tag + 1) % 8;
  for (int i = 0; i < 7; ++i) r.x[i] = c->x[i + 1];
  uint64_t a = c->x[0];
  r.x[7] = c->tag == 7 ? a * 31 : c->tag % 2 == 0 ? a + k : a ^ k;
  *o = r;
}
int main(void) {
  Cell c[64]; int64_t acc = 0;
  for (int i = 0; i < 64; ++i) c[i] = (Cell){0, {1, 2, 3, 4, 5, 6, 7, 8}};
  for (size_t i = 0; i < 10000000; ++i) {
    size_t from = i % 64, to = (i * 7 + 1) % 64;
    next(&c[to], &c[from], acc % 1000);
    acc = (uint64_t)acc + c[to].x[c[to].tag];
  }
  printf("%lld\n", (long long)acc);
}
