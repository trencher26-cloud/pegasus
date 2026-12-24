/* 128-bit division of the runtime: for every case, with the hardware divide
 * and with the portable one, the result must satisfy the two conditions that
 * define it: n = q * d + r and r < d. */
#include "../runtime/pegasus_rt.c"

static int failures = 0;

static void check(uint64_t nl, uint64_t nh, uint64_t dl, uint64_t dh) {
  for (int portable = 0; portable < 2; ++portable) {
    uint64_t o[4], h1, h2, h3;
    udivmod128(nl, nh, dl, dh, o, portable ? div_128by64_portable : div_128by64);
    /* q * d, all 256 bits: the part above 128 must vanish. */
    uint64_t p0 = mul_64x64(o[0], dl, &h1);
    uint64_t a = mul_64x64(o[0], dh, &h2), b = mul_64x64(o[1], dl, &h3);
    int over = h2 || h3 || (o[1] && dh);
    uint64_t p1 = h1 + a;
    over |= p1 < a;
    p1 += b;
    over |= p1 < b;
    uint64_t s0 = p0 + o[2], c = s0 < p0, s1 = p1 + o[3];
    over |= s1 < p1;
    s1 += c;
    over |= c && s1 == 0;
    int less = o[3] < dh || (o[3] == dh && o[2] < dl);
    if (over || !less || s0 != nl || s1 != nh) {
      if (++failures < 10)
        printf("FAIL %016llx%016llx / %016llx%016llx (portable %d)\n", (unsigned long long)nh, (unsigned long long)nl,
               (unsigned long long)dh, (unsigned long long)dl, portable);
    }
  }
}

static uint64_t seed = 0x9e3779b97f4a7c15ull;
static uint64_t rnd(void) {
  seed ^= seed << 13;
  seed ^= seed >> 7;
  seed ^= seed << 17;
  return seed * 0x2545f4914f6cdd1dull;
}

int main(int argc, char **argv) {
  static uint64_t e[600];
  int n = 0;
  long count = argc > 1 ? atol(argv[1]) : 3000000;
  /* Edges: 0, all ones, and 2^k - 1, 2^k, 2^k + 1. */
  e[n++] = 0;
  e[n++] = ~0ull;
  for (int k = 1; k < 64; k += 3)
    for (int d = -1; d < 2; ++d) e[n++] = (1ull << k) + (uint64_t)d;
  e[n++] = 1ull << 63;
  e[n++] = (1ull << 63) + 1;
  e[n++] = 0xffffffff00000000ull;
  for (int a = 0; a < n; ++a)
    for (int b = 0; b < n; ++b)
      for (int c = 0; c < n; c += 2)
        for (int d = 0; d < n; d += 2)
          if (e[c] | e[d]) check(e[a], e[b], e[c], e[d]);
  /* Random operands of every size, and dividends next to a multiple. */
  for (long k = 0; k < count; ++k) {
    uint64_t v[4] = {rnd(), rnd(), rnd(), rnd()};
    unsigned x = (unsigned)(rnd() % 128), y = (unsigned)(rnd() % 128);
    if (x < 64) { v[1] = 0; v[0] >>= 63 - x; } else v[1] >>= 127 - x;
    if (y < 64) { v[3] = 0; v[2] >>= 63 - y; } else v[3] >>= 127 - y;
    if (k % 4 == 0) { /* n = q * d - 1, 0 or 1 */
      uint64_t h, q = v[0] >> (rnd() % 64);
      uint64_t lo = mul_64x64(q, v[2], &h);
      h += q * v[3];
      uint64_t t = rnd() % 3;
      v[0] = lo + t - 1;
      v[1] = h + (t == 0 ? (lo == 0 ? ~0ull : 0) : (v[0] < lo));
    }
    if (v[2] | v[3]) check(v[0], v[1], v[2], v[3]);
  }
  printf("128-bit division: %d failures\n", failures);
  return failures != 0;
}
