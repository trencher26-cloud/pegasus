#include <stdint.h>
#include <stdio.h>
static uint32_t steps(uint64_t n) { uint32_t k = 0; while (n != 1) { n = n % 2 == 0 ? n / 2 : 3 * n + 1; ++k; } return k; }
int main(void) {
  uint32_t best = 0; uint64_t at = 0;
  for (uint64_t i = 1; i < 2000000; ++i) { uint32_t k = steps(i); if (k > best) { best = k; at = i; } }
  printf("(%llu, %u)\n", (unsigned long long)at, best);
}
