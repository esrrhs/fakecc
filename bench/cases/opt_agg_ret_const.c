package main;
import runtime;

typedef struct Pair {
    long long tag;
    long long val;
} Pair;

typedef Pair (*Fn)(long long *p, long long x);

static Pair make_pair(long long *p, long long x) {
    Pair r;
    r.tag = 2;
    r.val = p[0] + x;
    return r;
}

static Fn fp = make_pair;

int main(void) {
    long long x;
    long long s;
    int i;
    Pair r;
    x = 3;
    s = 0;
    for (i = 0; i < 1000000; i++) {
        r = fp(&x, (long long)i);
        s += r.tag + r.val;
    }
    runtime.printf("aggret %lld\n", s);
    return 0;
}
