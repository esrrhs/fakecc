/* Late FP folds: sole-use float constants and pointer loads fold into
 * SSE arithmetic memory operands (mulsd mem, addsd mem), negated float
 * literals fold, and storing +0.0 uses an immediate store. */
package main;
import runtime;

enum { N = 300000 };

__attribute__((noinline)) long long work(double *p, double x) {
    double acc = 0.0;
    int i;
    for (i = 0; i < N; i++) {
        acc += 1.5 * (*p) + -2.25;
        acc += (*p) * 0.5;
        *p = x;
        x += 0.25;
        if (acc > 1000.0)
            *p = 0.0;
    }
    return (long long)(acc * 1000.0);
}

int main(void) {
    double v = 3.25;
    long long r = work(&v, 1.0);
    runtime.printf("opt_fp_fold %lld %lld\n", r,
                   (long long)(v * 1000.0));
    return 0;
}
