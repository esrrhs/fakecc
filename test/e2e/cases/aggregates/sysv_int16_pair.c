// expect: 0
// Two INTEGER eightbytes: args in rdi+rsi (or rdx:rcx after two GP args),
// return in rax:rdx. Nested calls must not spill the pair through extra regs.
package main;

struct S { int a; int b; long long c; };
struct P { long long x; long long y; };

struct S id(struct S s) { return s; }
struct S neg(struct S s) { s.c = -s.c; return s; }
struct S nest(struct S s) { return neg(id(s)); }
struct P idp(struct P p) { return p; }

struct S third(long long a, long long b, struct S s) {
    s.a = (int)a;
    s.b = (int)b;
    s.c = s.c + a + b;
    return s;
}

int main(void) {
    struct S in;
    struct S out;
    struct P pin;
    struct P pout;
    in.a = 3;
    in.b = 4;
    in.c = 5;
    out = nest(in);
    if (out.a != 3 || out.b != 4 || out.c != -5) return 1;
    out = id(in);
    if (out.a != 3 || out.b != 4 || out.c != 5) return 2;
    pin.x = 11;
    pin.y = 22;
    pout = idp(pin);
    if (pout.x != 11 || pout.y != 22) return 3;
    out = third(7, 8, in);
    if (out.a != 7 || out.b != 8 || out.c != 20) return 4;
    return 0;
}
