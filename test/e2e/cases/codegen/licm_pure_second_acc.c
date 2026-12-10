/* Regression: LICM pure-call mul-fold must not delete a loop that carries
 * a second accumulator.  Hoisting the invariant pure call is fine; folding
 * the loop away would leave t at its preheader value (0). */
// expect: 0
// expect_stdout: two 8000000 1000000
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
    long long t;
    int i;
    x = 3;
    y = 5;
    s = 0;
    t = 0;
    for (i = 0; i < 1000000; i = i + 1) {
        s = s + fp(&x, &y);
        t = t + 1;
    }
    runtime.printf("two %lld %lld\n", s, t);
    return 0;
}
