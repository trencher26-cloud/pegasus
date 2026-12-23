#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
int main(void) {
  uint32_t total = 0;
  for (int r = 0; r < 10000; ++r) {
    bool c[8192]; memset(c, 0, sizeof c);
    for (size_t i = 2; i < 8192; ++i) if (!c[i]) { ++total; for (size_t j = i * i; j < 8192; j += i) c[j] = true; }
    __asm__ volatile("" : : "r"(c) : "memory");
  }
  printf("%u\n", total);
}
