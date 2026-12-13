#include <stdio.h>
int main(void) {
    long long x = -100, acc = 0;
    while (x < 100) { acc = acc + (x % 8) * 3 + (x / 8); x = x + 1; }
    printf("%lld\n", acc % 65536);
    return 0;
}
