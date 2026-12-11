/* Devirtualize calls through a never-stored static function pointer that
 * are not inside any loop.  O1 should emit direct `call inc` for both
 * calls in main, with no load of fp and no indirect `call *reg`. */
package main;
import runtime;

typedef long long (*Fn)(long long);

static long long inc(long long x) {
    return x + 1;
}

static Fn fp = inc;

int main(void) {
    long long a;
    long long b;
    a = fp(3);
    b = fp(4);
    runtime.printf("devirt_static_fp %lld %lld\n", a, b);
    return 0;
}
