package main;
import runtime;

/* Local aggregate filled field by field, then copied out as one 8-byte
 * chunk; and the reverse: one 8-byte chunk copied into a local, then read
 * field by field.  gcc -O1 writes/reads the fields on the other object
 * directly and does not bounce the aggregate through the stack. */
typedef struct Inst {
    unsigned char op;
    unsigned char a;
    unsigned char b;
    unsigned char c;
    int sbx;
} Inst;

static Inst code[256];

int main(void) {
    int i, r;
    unsigned acc;
    acc = 0;
    for (r = 0; r < 4000; r++) {
        for (i = 0; i < 256; i++) {
            Inst ins;
            ins.op = (unsigned char)(i + r);
            ins.a = (unsigned char)(i * 3 + r);
            ins.b = (unsigned char)(i * 5 + 1);
            ins.c = (unsigned char)(i * 7 + 2);
            ins.sbx = i + r;
            code[i] = ins;
        }
        for (i = 0; i < 256; i++) {
            Inst ins = code[i];
            acc += ins.op;
            acc += ins.a;
            acc += ins.b;
            acc += ins.c;
            acc += (unsigned)ins.sbx;
        }
    }
    runtime.printf("aggcopy %u\n", acc);
    return 0;
}
