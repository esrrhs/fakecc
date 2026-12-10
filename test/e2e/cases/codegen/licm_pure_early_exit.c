/* Early break must not be treated as a full known-trip mul fold. */
// expect: 0
// expect_stdout: early 88
package main;
import runtime;

typedef long long (*Fn)(long long *a, long long *b);

static long long pure_add(long long *a, long long *b) {
    return a[0] + b[0];
}

static Fn fp = pure_add;

int main(void) {
    long long x;
    long long y;
    long long s;
    int i;
    x = 3;
    y = 5;
    s = 0;
    for (i = 0; i < 1000000; i = i + 1) {
        s = s + fp(&x, &y);
        if (i == 10) break;
    }
    runtime.printf("early %lld\n", s);
    return 0;
}
