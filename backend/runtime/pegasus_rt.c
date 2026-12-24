/* Pegasus native runtime (spec/native.md §4): trap reporting and result
 * printing for executables produced by the native backend. Messages match
 * the reference interpreter's; exit status 101 on a trap, as `pegasus run`. */
#include <stdint.h>
#include <string.h>
#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <windows.h>
#else
#include <pthread.h>
#include <signal.h>
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "pegasus_rt_unicode.h"

#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h> /* _udiv128 */
#endif

static void udec(uint64_t lo, uint64_t hi, char *out) {
  char tmp[48];
  int n = 0;
  if (!lo && !hi) tmp[n++] = '0';
  while (lo || hi) {
    uint32_t limb[4] = {(uint32_t)(hi >> 32), (uint32_t)hi, (uint32_t)(lo >> 32), (uint32_t)lo};
    uint64_t rem = 0;
    for (int i = 0; i < 4; ++i) {
      uint64_t cur = (rem << 32) | limb[i];
      limb[i] = (uint32_t)(cur / 10);
      rem = cur % 10;
    }
    hi = ((uint64_t)limb[0] << 32) | limb[1];
    lo = ((uint64_t)limb[2] << 32) | limb[3];
    tmp[n++] = (char)('0' + rem);
  }
  for (int i = 0; i < n; ++i) out[i] = tmp[n - 1 - i];
  out[n] = 0;
}

/* Print a 128-bit value given as halves; signed values are negative when
 * the top bit of hi is set. */
void pg_rt_print_int(uint64_t lo, uint64_t hi, int32_t is_signed) {
  char buf[48];
  if (is_signed && (hi >> 63)) {
    uint64_t nlo = ~lo + 1, nhi = ~hi + (lo == 0);
    udec(nlo, nhi, buf);
    fputc('-', stdout);
  } else {
    udec(lo, hi, buf);
  }
  fputs(buf, stdout);
}

void pg_rt_print_str(const char *s) { fputs(s, stdout); }

/* Significant digits of the exact decimal expansion of any double. */
#define PG_RT_EXACT 767

/* Does 0.DIGITS (n digits) x 10^(exp+1) read back as v, in its own type? */
static int reads_back(const char *digits, int n, int exp, double v, int32_t is_f32) {
  char buf[48];
  snprintf(buf, sizeof buf, "%.*se%d", n, digits, exp - n + 1);
  return is_f32 ? strtof(buf, NULL) == (float)v : strtod(buf, NULL) == v;
}

/* The next n-digit decimal up. */
static void next_up(char *digits, int n, int *exp) {
  int i = n - 1;
  while (i >= 0 && digits[i] == '9') digits[i--] = '0';
  if (i >= 0) { ++digits[i]; return; }
  digits[0] = '1';
  ++*exp;
}

/* Print a float as the interpreter does (Rust's `{:?}`): the shortest digits
 * that read back as the same value, the closest such decimal if there are
 * several (a tie goes up); in scientific form below 1e-4 and from 1e16 up.
 * An `f32` arrives widened, which is exact. The rounding is done here, on
 * the exact expansion, because C libraries round ties differently. */
void pg_rt_print_float(double v, int32_t is_f32) {
  char exact[PG_RT_EXACT + 16], digits[24];
  int n, exp, exp10;
  if (v != v) { fputs("NaN", stdout); return; }
  if (signbit(v)) { fputc('-', stdout); v = -v; }
  if (v > 1.7976931348623157e308) { fputs("inf", stdout); return; }
  if (v == 0) { fputs("0.0", stdout); return; }
  snprintf(exact, sizeof exact, "%.*e", PG_RT_EXACT - 1, v); /* d.ddd...e[+-]xx */
  exp10 = atoi(strchr(exact, 'e') + 1);
  memmove(exact + 1, exact + 2, PG_RT_EXACT - 1); /* drop the point */
  for (n = 1;; ++n) {
    int up = exact[n] >= '5';
    exp = exp10;
    memcpy(digits, exact, (size_t)n);
    if (up) next_up(digits, n, &exp);
    if (n == 17 || reads_back(digits, n, exp, v, is_f32)) break;
    /* At a power of two the values below are twice as close as those above,
     * so the closest decimal can miss from below while the next one up,
     * further away, still reads back. */
    if (!up) {
      next_up(digits, n, &exp);
      if (reads_back(digits, n, exp, v, is_f32)) break;
    }
  }
  while (n > 1 && digits[n - 1] == '0') --n;
  digits[n] = 0;
  /* The thresholds are values of the float's own type. */
  if (v < (is_f32 ? (double)1e-4f : 1e-4) || v >= (is_f32 ? (double)1e16f : 1e16)) {
    fputc(digits[0], stdout);
    if (n > 1) printf(".%s", digits + 1);
    printf("e%d", exp);
  } else if (exp < 0) {
    fputs("0.", stdout);
    for (int i = -1; i > exp; --i) fputc('0', stdout);
    fputs(digits, stdout);
  } else {
    for (int i = 0; i <= exp; ++i) fputc(i < n ? digits[i] : '0', stdout);
    printf(".%s", n > exp + 1 ? digits + exp + 1 : "0");
  }
}

/* Write c as Rust's `{:?}` writes it inside a literal quoted with `quote`:
 * escaped if special, unprintable or combining, else in UTF-8. */
static void put_escaped(uint32_t c, char quote) {
  const size_t count = sizeof pg_rt_escaped / sizeof pg_rt_escaped[0];
  size_t lo = 0, hi = count;
  if (c == '\\' || c == (unsigned char)quote) {
    fputc('\\', stdout);
    fputc((int)c, stdout);
    return;
  }
  if (c >= 0x20 && c < 0x7f) { fputc((int)c, stdout); return; }
  if (c == 0) { fputs("\\0", stdout); return; }
  if (c == '\t') { fputs("\\t", stdout); return; }
  if (c == '\r') { fputs("\\r", stdout); return; }
  if (c == '\n') { fputs("\\n", stdout); return; }
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (c > pg_rt_escaped[mid][1]) lo = mid + 1;
    else hi = mid;
  }
  if (lo < count && c >= pg_rt_escaped[lo][0]) {
    printf("\\u{%x}", (unsigned)c);
  } else if (c < 0x800) {
    fputc((int)(0xc0 | c >> 6), stdout);
    fputc((int)(0x80 | (c & 63)), stdout);
  } else if (c < 0x10000) {
    fputc((int)(0xe0 | c >> 12), stdout);
    fputc((int)(0x80 | (c >> 6 & 63)), stdout);
    fputc((int)(0x80 | (c & 63)), stdout);
  } else {
    fputc((int)(0xf0 | c >> 18), stdout);
    fputc((int)(0x80 | (c >> 12 & 63)), stdout);
    fputc((int)(0x80 | (c >> 6 & 63)), stdout);
    fputc((int)(0x80 | (c & 63)), stdout);
  }
}

/* Print a `char` as the interpreter does (Rust's `{:?}`). */
void pg_rt_print_char(uint32_t c) {
  fputc('\'', stdout);
  put_escaped(c, '\'');
  fputc('\'', stdout);
}

/* Print a `str` as the interpreter does (Rust's `{:?}`). The text is
 * well-formed UTF-8 (checked when the PIRB is read) and may contain NUL. */
void pg_rt_print_text(const unsigned char *s, uint64_t len) {
  fputc('"', stdout);
  for (uint64_t i = 0; i < len;) {
    uint32_t c = s[i];
    unsigned n = c < 0x80 ? 1 : c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    if (n > 1) c &= 0x7fu >> n;
    for (unsigned k = 1; k < n && i + k < len; ++k) c = c << 6 | (s[i + k] & 63);
    put_escaped(c, '"');
    i += n;
  }
  fputc('"', stdout);
}

/* ---- `print`: the value as it is (a `str` or `char` without quotes), then
 * a line break. Numbers and `bool` use the functions above. */

_Noreturn void pg_rt_trap(const char *msg);

void pg_rt_write_str(const unsigned char *s, uint64_t len) { fwrite(s, 1, (size_t)len, stdout); }

void pg_rt_write_char(uint32_t c) {
  unsigned char b[4];
  size_t n = 0;
  if (c < 0x80) {
    b[n++] = (unsigned char)c;
  } else {
    if (c >= 0x10000) b[n++] = (unsigned char)(0xf0 | c >> 18);
    else if (c >= 0x800) b[n++] = (unsigned char)(0xe0 | c >> 12);
    else b[n++] = (unsigned char)(0xc0 | c >> 6);
    if (c >= 0x10000) b[n++] = (unsigned char)(0x80 | (c >> 12 & 63));
    if (c >= 0x800) b[n++] = (unsigned char)(0x80 | (c >> 6 & 63));
    b[n++] = (unsigned char)(0x80 | (c & 63));
  }
  fwrite(b, 1, n, stdout);
}

void pg_rt_end_line(void) {
  putc('\n', stdout);
  if (ferror(stdout)) pg_rt_trap("cannot write to standard output");
}

/* At the end of the program: everything printed must have arrived. */
static void finish_output(void) {
  if (fflush(stdout) != 0 || ferror(stdout)) pg_rt_trap("cannot write to standard output");
}

/* ---- 128-bit division: PIR's u128 and i128, which LLVM would turn into
 * compiler-rt calls that do not exist everywhere (MSVC). */

static uint64_t mul_64x64(uint64_t a, uint64_t b, uint64_t *hi) {
  uint64_t al = (uint32_t)a, ah = a >> 32, bl = (uint32_t)b, bh = b >> 32;
  uint64_t ll = al * bl, lh = al * bh, hl = ah * bl;
  uint64_t mid = (ll >> 32) + (uint32_t)lh + (uint32_t)hl;
  *hi = ah * bh + (lh >> 32) + (hl >> 32) + (mid >> 32);
  return mid << 32 | (uint32_t)ll;
}

static unsigned leading_zeros(uint64_t v) { /* v != 0 */
  unsigned n = 0;
  for (unsigned k = 32; k; k >>= 1)
    if (!(v >> (64 - k))) { n += k; v <<= k; }
  return n;
}

/* (hi:lo) / d for hi < d: schoolbook division with two 32-bit quotient digits
 * (Knuth, TAOCP vol. 2, 4.3.1, algorithm D). */
static uint64_t div_128by64_portable(uint64_t hi, uint64_t lo, uint64_t d, uint64_t *rem) {
  unsigned s = leading_zeros(d);
  uint64_t q = 0;
  d <<= s;
  if (s) hi = hi << s | lo >> (64 - s);
  lo <<= s;
  uint64_t dh = d >> 32, dl = (uint32_t)d;
  for (int k = 0; k < 2; ++k) {
    uint64_t next = k ? (uint32_t)lo : lo >> 32;
    uint64_t digit = hi / dh, r = hi % dh;
    /* The estimate is at most two too large. */
    while (digit >> 32 || digit * dl > (r << 32 | next)) {
      --digit;
      r += dh;
      if (r >> 32) break;
    }
    hi = (hi << 32 | next) - digit * d; /* exact modulo 2^64 */
    q = q << 32 | digit;
  }
  *rem = hi >> s;
  return q;
}

static uint64_t div_128by64(uint64_t hi, uint64_t lo, uint64_t d, uint64_t *rem) {
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  uint64_t q, r;
  __asm__("divq %4" : "=a"(q), "=d"(r) : "a"(lo), "d"(hi), "r"(d) : "cc");
  *rem = r;
  return q;
#elif defined(_MSC_VER) && _MSC_VER >= 1920 && defined(_M_X64)
  return _udiv128(hi, lo, d, rem);
#else
  return div_128by64_portable(hi, lo, d, rem);
#endif
}

/* out = { quotient low, high, remainder low, high } of n / d, unsigned; d is
 * not zero. At most two hardware divisions. */
static void udivmod128(uint64_t nl, uint64_t nh, uint64_t dl, uint64_t dh, uint64_t *out,
                       uint64_t (*div)(uint64_t, uint64_t, uint64_t, uint64_t *)) {
  uint64_t r;
  if (dh == 0) {
    out[1] = nh < dl ? 0 : nh / dl;
    out[0] = div(nh < dl ? nh : nh % dl, nl, dl, &r);
    out[2] = r;
    out[3] = 0;
    return;
  }
  if (nh < dh || (nh == dh && nl < dl)) {
    out[0] = out[1] = 0;
    out[2] = nl;
    out[3] = nh;
    return;
  }
  /* The quotient fits 64 bits. Divide n/2 by the top 64 bits of the
   * normalized d: the estimate is exact or one too large, so start one lower
   * and correct up (Hacker's Delight, 9-5). */
  unsigned s = leading_zeros(dh);
  uint64_t top = s ? dh << s | dl >> (64 - s) : dh;
  uint64_t q = div(nh >> 1, nh << 63 | nl >> 1, top, &r) >> (63 - s);
  if (q) --q;
  uint64_t ph, pl = mul_64x64(q, dl, &ph);
  ph += q * dh;
  uint64_t rl = nl - pl, rh = nh - ph - (nl < pl);
  if (rh > dh || (rh == dh && rl >= dl)) {
    ++q;
    rh = rh - dh - (rl < dl);
    rl -= dl;
  }
  out[0] = q;
  out[1] = 0;
  out[2] = rl;
  out[3] = rh;
}

void pg_rt_udivmod128(uint64_t nl, uint64_t nh, uint64_t dl, uint64_t dh, uint64_t *out) {
  udivmod128(nl, nh, dl, dh, out, div_128by64);
}

/* 128-bit integers and floats. compiler-rt has these conversions, but the
 * Windows link does not (like the 128-bit division above). */

static double pow2(int e) { /* 2^e, normal range only */
  uint64_t b = (uint64_t)(1023 + e) << 52;
  double d;
  memcpy(&d, &b, sizeof d);
  return d;
}

/* The float with `digits` significant bits (24 or 53) nearest to the integer,
 * ties to even. A double holds both kinds exactly, 2^128 included. */
double pg_rt_int128_to_float(uint64_t lo, uint64_t hi, int32_t is_signed, int32_t digits) {
  int neg = is_signed && hi >> 63;
  if (neg) {
    lo = ~lo + 1;
    hi = ~hi + (lo == 0);
  }
  int top = hi ? 127 - (int)leading_zeros(hi) : lo ? 63 - (int)leading_zeros(lo) : -1;
  int s = top + 1 - digits; /* bits that do not fit */
  double d;
  if (s <= 0) {
    d = (double)lo; /* below 2^53 */
  } else {
    uint64_t m = s >= 64 ? hi >> (s - 64) : lo >> s | hi << 1 << (63 - s);
    uint64_t below = s > 64 ? hi & (((uint64_t)1 << (s - 64)) - 1) : 0; /* dropped bits, high part */
    uint64_t rest = s >= 64 ? lo : lo & (((uint64_t)1 << s) - 1);
    uint64_t hh = s > 64 ? (uint64_t)1 << (s - 65) : 0, hl = s > 64 ? 0 : (uint64_t)1 << (s - 1); /* one half */
    int more = below > hh || (below == hh && rest > hl), half = below == hh && rest == hl;
    m += more || (half && (m & 1));
    d = (double)m * pow2(s);
  }
  return neg ? -d : d;
}

/* The integer part of x, clamped to the range of the target; NaN gives 0. */
void pg_rt_float_to_int128(double x, int32_t is_signed, uint64_t *out) {
  uint64_t b, lo = 0, hi = 0;
  memcpy(&b, &x, sizeof b);
  int neg = (int)(b >> 63), e = (int)(b >> 52 & 0x7ff) - 1023;
  uint64_t m = (b & (((uint64_t)1 << 52) - 1)) | (uint64_t)1 << 52;
  if (x != x || e < 0 || (neg && !is_signed)) {
    /* 0 */
  } else if (e >= (is_signed ? 127 : 128)) {
    hi = is_signed ? (neg ? (uint64_t)1 << 63 : ~(uint64_t)0 >> 1) : ~(uint64_t)0;
    lo = neg ? 0 : ~(uint64_t)0;
    neg = 0;
  } else if (e <= 52) {
    lo = m >> (52 - e);
  } else {
    int s = e - 52; /* 1 .. 75 */
    lo = s >= 64 ? 0 : m << s;
    hi = s >= 64 ? m << (s - 64) : m >> (64 - s);
  }
  if (neg) {
    lo = ~lo + 1;
    hi = ~hi + (lo == 0);
  }
  out[0] = lo;
  out[1] = hi;
}

/* `x ** y` on floats: the C library's pow, which the interpreter calls too.
 * A runtime function, so that LLVM cannot fold or rewrite the call into
 * something that rounds differently. */
double pg_rt_pow(double x, double y) { return pow(x, y); }

/* `x ** n` with an integer exponent: repeated squaring, operation for
 * operation the interpreter's powi_f64 / powi_f32. */
double pg_rt_powi(double x, int32_t n) {
  uint32_t e = n < 0 ? 0u - (uint32_t)n : (uint32_t)n;
  double acc = 1;
  for (;;) {
    if (e & 1) acc *= x;
    e >>= 1;
    if (!e) break;
    x *= x;
  }
  return n < 0 ? 1 / acc : acc;
}
float pg_rt_powif(float x, int32_t n) {
  uint32_t e = n < 0 ? 0u - (uint32_t)n : (uint32_t)n;
  float acc = 1;
  for (;;) {
    if (e & 1) acc *= x;
    e >>= 1;
    if (!e) break;
    x *= x;
  }
  return n < 0 ? 1 / acc : acc;
}

_Noreturn void pg_rt_trap(const char *msg) {
  fflush(stdout);
  fprintf(stderr, "trap: %s\n", msg);
  exit(101);
}

_Noreturn void pg_rt_trap_shift(uint64_t lo, uint64_t hi, const char *ty, uint32_t bits) {
  char buf[48];
  udec(lo, hi, buf);
  fflush(stdout);
  fprintf(stderr, "trap: attempt to shift by %s, not less than the bit width of `%s` (%u)\n", buf, ty, bits);
  exit(101);
}

_Noreturn void pg_rt_trap_index(uint64_t len, uint64_t lo, uint64_t hi) {
  char buf[48];
  udec(lo, hi, buf);
  fflush(stdout);
  fprintf(stderr, "trap: index out of bounds: the length is %llu but the index is %s\n", (unsigned long long)len, buf);
  exit(101);
}

/* Stack for the program thread: enough for the depth limit (100 000
 * frames) with room for large frames. Reserved, committed on demand. */
#define PG_RT_STACK ((size_t)4 << 30)

#ifdef _WIN32
static DWORD WINAPI pg_rt_thread(LPVOID f) {
  ((void (*)(void))f)();
  return 0;
}
void pg_rt_run(void (*program)(void)) {
  /* Byte-exact output, as the interpreter's: no "\n" -> "\r\n" translation. */
  _setmode(_fileno(stdout), _O_BINARY);
  _setmode(_fileno(stderr), _O_BINARY);
  HANDLE h = CreateThread(NULL, PG_RT_STACK, pg_rt_thread, (LPVOID)program, STACK_SIZE_PARAM_IS_A_RESERVATION, NULL);
  if (!h) { program(); finish_output(); return; }
  WaitForSingleObject(h, INFINITE);
  CloseHandle(h);
  finish_output();
}
#else
static void *pg_rt_thread(void *f) {
  ((void (*)(void))f)();
  return NULL;
}
void pg_rt_run(void (*program)(void)) {
  pthread_attr_t a;
  pthread_t t;
  signal(SIGPIPE, SIG_IGN); /* a closed pipe is a trap, as in the interpreter */
  pthread_attr_init(&a);
  if (pthread_attr_setstacksize(&a, PG_RT_STACK) != 0 || pthread_create(&t, &a, pg_rt_thread, (void *)program) != 0) {
    pthread_attr_destroy(&a);
    program();
    finish_output();
    return;
  }
  pthread_attr_destroy(&a);
  pthread_join(t, NULL);
  finish_output();
}
#endif
