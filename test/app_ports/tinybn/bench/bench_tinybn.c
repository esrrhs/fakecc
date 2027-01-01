/* Benchmark workload for tinybn: 1024-bit bignum mul/divmod/add/xor. */
package main;

import tinybn;
import runtime;

int main(void) {
    tinybn.bn a, b, c, q, r, m;
    tinybn.bignum_from_string(&a, "123456789abcdef0fedcba987654321011223344556677889900aabbccddeeff", 64);
    tinybn.bignum_from_string(&b, "0f1e2d3c4b5a69788796a5b4c3d2e1f00123456789abcdef", 48);
    tinybn.bignum_from_string(&m, "fffffffffffffffffffffffffffffffffffffffefffffc2f", 48);

    int i;
    for (i = 0; i < 600; i++) {
        tinybn.bignum_mul(&a, &b, &c);
        tinybn.bignum_divmod(&c, &m, &q, &r);
        tinybn.bignum_add(&r, &b, &a);
        tinybn.bignum_xor(&b, &q, &b);
        tinybn.bignum_inc(&b);
    }

    char out[260];
    tinybn.bignum_to_string(&a, out, 256);
    runtime.printf("tinybn %s\n", out);
    return 0;
}
