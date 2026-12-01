// expect: 0
// imm64 ^ induction must use k, not the loop bound (0x40 or 0x1000).
// arr[i].field |= x must update that element only.
package main;
struct E { long long field; int tag; };
int test_xor(void) {
    unsigned long long p[64];
    unsigned long k;
    for (k = 0; k < 64; k++) p[k] = 0x5151C0DEC0DEULL ^ k;
    for (k = 0; k < 64; k++) {
        if (p[k] != (0x5151C0DEC0DEULL ^ k)) return 1;
    }
    return 0;
}
int test_xor_bound(void) {
    unsigned long long p[4096];
    unsigned long k;
    for (k = 0; k < 4096; k++) p[k] = 0x5151C0DEC0DEULL ^ k;
    if (p[0] != 0x5151C0DEC0DEULL) return 5;
    if (p[1] != (0x5151C0DEC0DEULL ^ 1ULL)) return 6;
    if (p[4095] != (0x5151C0DEC0DEULL ^ 4095ULL)) return 7;
    return 0;
}
int test_or(void) {
    struct E arr[4];
    int i;
    for (i = 0; i < 4; i++) { arr[i].field = 0; arr[i].tag = i; }
    arr[2].field |= 0x11;
    if (arr[0].field != 0 || arr[1].field != 0) return 2;
    if (arr[2].field != 0x11 || arr[2].tag != 2) return 3;
    if (arr[3].field != 0 || arr[3].tag != 3) return 4;
    return 0;
}
int main(void) {
    int a = test_xor();
    int b = test_or();
    int c = test_xor_bound();
    if (a) return a;
    if (b) return b;
    return c;
}
