#include <stdint.h>
#include <stdio.h>
#include <string.h>
static uint32_t code(const char *s) {
  return !strcmp(s, "get") ? 1 : !strcmp(s, "put") ? 2 : !strcmp(s, "post") ? 3 : !strcmp(s, "patch") ? 4
       : !strcmp(s, "delete") ? 5 : !strcmp(s, "options") ? 6 : 7;
}
int main(void) {
  static const char *const words[] = {"get", "options", "delete", "head", "put", "patch", "post", "trace"};
  uint32_t acc = 1;
  for (uint32_t i = 0; i < 100000000; ++i) acc = acc * 31 + code(words[acc >> 5 & 7]);
  printf("%u\n", acc);
}
