#include <stdio.h>
typedef unsigned __int128 u;
int main(void) {
  u x = ~(u)0 - 158, acc = 0;
  for (u i = 0; i < 3000000; ++i) {
    u d = (i + 3) * 1000000007u;
    acc = acc ^ (x / d) ^ (x % (d * 18446744073709551557ull));
    x -= 987654321987654321ull;
  }
  char b[48]; int n = 48; b[--n] = 0; do b[--n] = (char)('0' + (int)(acc % 10)); while (acc /= 10);
  puts(b + n);
}
