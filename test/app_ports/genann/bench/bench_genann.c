/* Benchmark workload for genann: MLP training + inference. */
package main;

import genann;
import runtime;

extern void srand(unsigned int seed);

int main(void) {
    srand(42);
    genann.genann *ann = genann.genann_init(4, 2, 16, 2);
    if (!ann) return 1;

    /* Deterministic weight initialization */
    unsigned int rng = 0x12345678u;
    int i;
    for (i = 0; i < ann->total_weights; i++) {
        rng = rng * 1664525u + 1013904223u;
        ann->weight[i] = ((double)(rng & 0xffffu) / 65536.0) - 0.5;
    }

    double inp[4], tgt[2];
    int step;
    for (step = 0; step < 12000; step++) {
        int pat = step & 15;
        inp[0] = (pat & 1) ? 1.0 : 0.0;
        inp[1] = (pat & 2) ? 1.0 : 0.0;
        inp[2] = (pat & 4) ? 1.0 : 0.0;
        inp[3] = (pat & 8) ? 1.0 : 0.0;
        tgt[0] = ((pat & 1) ^ ((pat >> 1) & 1)) ? 1.0 : 0.0;
        tgt[1] = (((pat >> 2) & 1) ^ ((pat >> 3) & 1)) ? 1.0 : 0.0;
        genann.genann_train(ann, inp, tgt, 0.2);
    }

    double sum = 0.0;
    for (step = 0; step < 16; step++) {
        inp[0] = (step & 1) ? 1.0 : 0.0;
        inp[1] = (step & 2) ? 1.0 : 0.0;
        inp[2] = (step & 4) ? 1.0 : 0.0;
        inp[3] = (step & 8) ? 1.0 : 0.0;
        const double *out = genann.genann_run(ann, inp);
        sum += out[0] + out[1];
    }
    genann.genann_free(ann);
    runtime.printf("genann %.6f\n", sum);
    return 0;
}
