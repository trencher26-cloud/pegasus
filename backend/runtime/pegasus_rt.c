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
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "pegasus_rt_unicode.h"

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

/* Print a char as the interpreter does (Rust's `{:?}`), in UTF-8. */
void pg_rt_print_char(uint32_t c) {
  size_t lo = 0, hi = sizeof pg_rt_escaped / sizeof pg_rt_escaped[0];
  fputc('\'', stdout);
  while (lo < hi) {
    size_t mid = (lo + hi) / 2;
    if (c > pg_rt_escaped[mid][1]) lo = mid + 1;
    else hi = mid;
  }
  if (c == 0) fputs("\\0", stdout);
  else if (c == '\t') fputs("\\t", stdout);
  else if (c == '\r') fputs("\\r", stdout);
  else if (c == '\n') fputs("\\n", stdout);
  else if (c == '\'') fputs("\\'", stdout);
  else if (c == '\\') fputs("\\\\", stdout);
  else if (lo < sizeof pg_rt_escaped / sizeof pg_rt_escaped[0] && c >= pg_rt_escaped[lo][0]) {
    printf("\\u{%x}", (unsigned)c);
  } else if (c < 0x80) {
    fputc((int)c, stdout);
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
  fputc('\'', stdout);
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

/* Active Pegasus frames; every function checks it against the depth limit. */
uint64_t pg_rt_depth = 0;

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
  if (!h) { program(); return; }
  WaitForSingleObject(h, INFINITE);
  CloseHandle(h);
  fflush(stdout);
}
#else
static void *pg_rt_thread(void *f) {
  ((void (*)(void))f)();
  return NULL;
}
void pg_rt_run(void (*program)(void)) {
  pthread_attr_t a;
  pthread_t t;
  pthread_attr_init(&a);
  if (pthread_attr_setstacksize(&a, PG_RT_STACK) != 0 || pthread_create(&t, &a, pg_rt_thread, (void *)program) != 0) {
    pthread_attr_destroy(&a);
    program();
    fflush(stdout);
    return;
  }
  pthread_attr_destroy(&a);
  pthread_join(t, NULL);
  fflush(stdout);
}
#endif
