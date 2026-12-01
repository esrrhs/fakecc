// expect: 0
// struct { ull; uchar[n] } aligns to 8. The next ull must not sit on the
// tail of a short flexible-looking array.
package main;
static const struct { unsigned long long hdr; unsigned char b[1]; } a = { 1, { 2 } };
static const struct { unsigned long long hdr; unsigned char b[3]; } c = { 3, { 4, 5, 6 } };
static unsigned long long tail = 9;
int main(void) {
    if (((unsigned long long)&a & 7) != 0) return 1;
    if (((unsigned long long)&c & 7) != 0) return 2;
    if (((unsigned long long)&tail & 7) != 0) return 3;
    if (a.hdr != 1 || a.b[0] != 2) return 4;
    if (c.hdr != 3 || c.b[0] != 4 || c.b[2] != 6) return 5;
    return (int)tail == 9 ? 0 : 6;
}
