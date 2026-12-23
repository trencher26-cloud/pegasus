#include <stdint.h>
#include <stdio.h>
typedef struct { uint64_t (*f)(uint64_t, uint64_t); uint64_t env; } Fn;
static uint64_t add(uint64_t n, uint64_t x) { return x + n; }
static uint64_t mix(uint64_t k, uint64_t x) { return x * 6364136223846793005ull ^ k; }
static uint64_t shift(uint64_t e, uint64_t x) { (void)e; return x >> 7; }
static Fn pick(uint64_t k) { return k % 3 == 0 ? (Fn){add, k} : k % 3 == 1 ? (Fn){mix, k} : (Fn){shift, 0}; }
int main(void) {
  uint64_t acc = 1;
  for (uint64_t i = 0; i < 100000000; ++i) { Fn f = pick(acc % 7); acc = f.f(f.env, acc) + i; }
  printf("%llu\n", (unsigned long long)acc);
}
