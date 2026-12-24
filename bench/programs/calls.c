#include <stdint.h>
#include <stdio.h>
typedef struct { int64_t lo, hi, seed, step; } Box4;
static __attribute__((noinline)) int64_t walk(const Box4 *b, int64_t depth, int64_t key) {
    if (depth == 0) return (int64_t)((uint64_t)(b->seed ^ key) + (uint64_t)b->lo);
    int64_t l = walk(b, depth - 1, (int64_t)((uint64_t)key * 31 + (uint64_t)b->step));
    int64_t r = walk(b, depth - 1, key ^ b->hi);
    return (int64_t)((uint64_t)l + (uint64_t)r * 3);
}
int main(void) {
    Box4 b = {3, 1000003, 77, 13};
    printf("%lld\n", (long long)walk(&b, 26, 1));
}
