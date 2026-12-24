// The C twin of bits.peg.
#include <stdint.h>
#include <stdio.h>
int main(void){ uint64_t x=88172645463325252ull,acc=1000000000000ull; for(int i=0;i<100000000;i++){ x^=x<<13; x^=x>>7; x^=x<<17; if((x&1)==0) acc+=x&255; else acc-=x&127; } printf("%llu\n",(unsigned long long)acc); }
