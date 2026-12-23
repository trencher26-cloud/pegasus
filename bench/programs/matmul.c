#include <stdio.h>
#define N 48
static __attribute__((noinline)) void mul(double a[N][N], double b[N][N], double o[N][N]) {
  for (int i = 0; i < N; ++i) for (int j = 0; j < N; ++j) { double s = 0; for (int k = 0; k < N; ++k) s += a[i][k] * b[k][j]; o[i][j] = s * 0.0138; }
}
int main(void) {
  static double a[N][N], b[N][N], c[N][N];
  for (int i = 0; i < N; ++i) for (int j = 0; j < N; ++j) { a[i][j] = 0.5; b[i][j] = 1.5; }
  for (int i = 0; i < N; ++i) { a[i][i] = 2; b[i][N - 1 - i] = 0.25; }
  for (int r = 0; r < 1500; ++r) { mul(a, b, c); mul(c, b, a); }
  printf("%.17g\n", a[3][5] + c[7][11]);
}
