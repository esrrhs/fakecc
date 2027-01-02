// expect: 0
// Regression test for src/codegen.c cmp_gap_ok / IR_FCMP fusion across IR_LABEL.
// When LICM hoists an integer or floating-point compare before a loop header
// label, codegen must NOT fuse that compare across IR_LABEL into a loop-body
// branch: the compare operand's register can be legally reused inside the loop.
package main;

typedef struct Net {
    int inputs;
    int hidden_layers;
    int hidden;
    int outputs;
} Net;

int run_int_cmp_loop(const Net *net, const double *dd, const double *ww, double *out) {
    int total_iters = 0;
    for (int h = net->hidden_layers - 1; h >= 0; --h) {
        for (int j = 0; j < net->hidden; ++j) {
            double delta = 0.0;
            int lim = (h == net->hidden_layers - 1) ? net->outputs : net->hidden;
            for (int k = 0; k < lim; ++k) {
                delta += dd[k] * ww[k * (net->hidden + 1) + j + 1];
                total_iters++;
            }
            out[h * net->hidden + j] = delta;
        }
    }
    return total_iters;
}

int run_fcmp_loop(double x, double thresh, const double *arr, int n) {
    int is_small = (x < thresh);
    int acc = 0;
    for (int i = 0; i < n; ++i) {
        /* Clobber XMM registers inside the loop body. */
        double t0 = arr[i] * 1.5 + 0.25;
        double t1 = t0 * t0 - arr[i];
        double t2 = t1 * 0.5 + t0;
        if (is_small) {
            acc += (t2 > 0.0) ? 1 : 2;
        } else {
            acc += (t2 > 0.0) ? 10 : 20;
        }
    }
    return acc;
}

int main(void) {
    Net net;
    net.inputs = 4;
    net.hidden_layers = 2;
    net.hidden = 6;
    net.outputs = 2;

    double dd[8];
    double ww[64];
    double out[16];
    for (int i = 0; i < 8; i++) dd[i] = (double)(i + 1) * 0.5;
    for (int i = 0; i < 64; i++) ww[i] = (double)((i % 7) + 1) * 0.25;

    /* h=1: 6 * 2 = 12 iters; h=0: 6 * 6 = 36 iters; total = 48. */
    int iters = run_int_cmp_loop(&net, dd, ww, out);
    if (iters != 48) return 1;

    int a1 = run_fcmp_loop(1.0, 2.0, dd, 8);
    int a2 = run_fcmp_loop(3.0, 2.0, dd, 8);
    if (a1 != 8 || a2 != 80) return 2;
    return 0;
}
