/* Benchmark workload for tinyexpr: expression compile + eval loop. */
package main;

import tinyexpr;
import runtime;

int main(void) {
    double x = 0.0, y = 0.0;
    tinyexpr.te_variable vars[2];
    vars[0].name = "x";
    vars[0].address = &x;
    vars[0].type = 0;
    vars[0].context = 0;
    vars[1].name = "y";
    vars[1].address = &y;
    vars[1].type = 0;
    vars[1].context = 0;

    int err = 0;
    tinyexpr.te_expr *e1 = tinyexpr.te_compile("sin(x)*cos(y) + sqrt(x*x + y*y + 1.0)", vars, 2, &err);
    tinyexpr.te_expr *e2 = tinyexpr.te_compile("log(1.0 + x*x) / (1.0 + exp(-y)) + (x - y)*(x + y)*0.25", vars, 2, &err);
    if (!e1 || !e2) return 1;

    double sum = 0.0;
    int i;
    for (i = 0; i < 60000; i++) {
        x = (double)(i % 97) * 0.05 - 2.4;
        y = (double)((i * 13) % 89) * 0.04 - 1.7;
        sum += tinyexpr.te_eval(e1) + tinyexpr.te_eval(e2);
    }
    tinyexpr.te_free(e1);
    tinyexpr.te_free(e2);

    /* Also exercise parser/compiler repeatedly */
    for (i = 0; i < 2000; i++) {
        x = (double)(i & 31) * 0.1;
        y = (double)((i >> 5) & 31) * 0.1;
        tinyexpr.te_expr *e = tinyexpr.te_compile("(x + 1.5) * (y - 2.25) / (x*x + 1.0)", vars, 2, &err);
        sum += tinyexpr.te_eval(e);
        tinyexpr.te_free(e);
    }
    runtime.printf("tinyexpr %.6f\n", sum);
    return 0;
}
