/* Hoist a loop-invariant pure call, and convert a never-stored static
 * function-pointer load into a direct call.  With a known trip count the
 * repeated integer accumulation becomes one multiply. */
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
    for (i = 0; i < 1000000; i++)
        s += fp(&x, &y);
    runtime.printf("licm_pure_call %lld\n", s);
    return 0;
}
