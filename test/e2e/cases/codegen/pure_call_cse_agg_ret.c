// expect: 0
// Regression: opt_pure_call_cse must not replace a duplicate pure call that
// returns a multi-eightbyte aggregate with a COPY of only the low result.
package main;
typedef struct { int type_; int flag_; long raw_; } CVar;
const int VAR_BOOL = 1;
CVar flcc_bool(int b) {
    CVar v;
    v.type_ = VAR_BOOL;
    v.flag_ = 0;
    v.raw_ = b ? 1 : 0;
    return v;
}
volatile int gnc = 1;
long sinkv[4];
void take(CVar v, int i) { sinkv[i] = v.raw_; }
__attribute__((noinline)) void dirty(void) {
    volatile long buf[16];
    for (int i = 0; i < 16; i++) buf[i] = 0x5f6c72313038L;
    sinkv[3] = buf[0];
}
static long f(int nc) {
    dirty();
    CVar a = flcc_bool(nc);
    take(a, 0);
    dirty();
    CVar b = flcc_bool(nc);
    take(b, 1);
    return sinkv[0] * 100 + sinkv[1];
}
int main(void) {
    int nc = gnc;
    long r = f(nc);
    long exp = nc ? 101 : 0;
    return r == exp ? 0 : 1;
}
