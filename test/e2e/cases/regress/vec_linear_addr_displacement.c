// expect: 0
// Vector accesses to addresses differing by a constant can reuse address registers.
package main;

char lead = 1;
int src[128];
int dst[128];
int init[32] = {1, 2, 3};
int high[32] __attribute__((aligned(128)));

static void accumulate(int *out, const int *in, int factor) {
    for (int j = 0; j < 44; j++)
        out[j] += factor * in[j];
}

static void changing(const int *base, int *out) {
    long saved = (long)(base + 1);
    long x = (long)base;
    for (int j = 0; j < 40; j++) {
        long a = x + (long)j * 4;
        x = saved;
        out[j] += *(const int *)a * 3 + base[j + 1];
    }
}

int main(void) {
    if (((unsigned long)high & 127) != 0) return 1;
    int ref[128];
    for (int i = 0; i < 128; i++) {
        src[i] = i * 3 - 17;
        dst[i] = i - 9;
        ref[i] = dst[i];
    }
    for (int i = 0; i < 3; i++) {
        int off = i * 40;
        accumulate(dst + off + 1, src + off + 3, i + 2);
        for (int j = 0; j < 44; j++) {
            volatile int f = i + 2;
            ref[off + 1 + j] += f * src[off + 3 + j];
        }
    }
    for (int i = 0; i < 128; i++)
        if (dst[i] != ref[i]) return 2;

    /* Exact overlap: each element must be read before or as it is updated. */
    accumulate(dst + 2, dst + 2, 3);
    for (int j = 0; j < 44; j++) {
        volatile int v = ref[j + 2];
        ref[j + 2] += v * 3;
    }
    for (int i = 0; i < 128; i++)
        if (dst[i] != ref[i]) return 3;

    changing(src, dst);
    for (int j = 0; j < 40; j++) {
        volatile int v = src[j == 0 ? 0 : j + 1];
        ref[j] += v * 3 + src[j + 1];
    }
    for (int i = 0; i < 128; i++)
        if (dst[i] != ref[i]) return 4;
    return (lead == 1 && init[0] == 1 && init[2] == 3 && init[31] == 0) ? 0 : 5;
}
