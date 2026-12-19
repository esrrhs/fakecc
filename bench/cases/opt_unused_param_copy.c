package main;
import runtime;

typedef struct Pair {
    long long tag;
    long long val;
} Pair;

typedef long long (*Fn)(long long *a, long long *b, Pair v);

static long long use_second(long long *a, long long *b, Pair v) {
    return a[0] + b[0] + v.val;
}

static Fn fp = use_second;

int main(void) {
    long long x;
    long long y;
    Pair v;
    long long s;
    int i;
    x = 3;
    y = 5;
    v.tag = 9;
    v.val = 4;
    s = 0;
    for (i = 0; i < 1000000; i++)
        s += fp(&x, &y, v);
    runtime.printf("unused_param %lld\n", s);
    return 0;
}
