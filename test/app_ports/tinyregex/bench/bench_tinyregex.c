/* Benchmark workload for tinyregex: regex compilation + scanning. */
package main;

import tinyregex;
import runtime;

static const char *lines[8] = {
    "2027-01-01 12:34:56 INFO  user_42 logged in from 192.168.1.105 latency=12.45ms",
    "2027-01-01 12:34:57 WARN  retry_count=3 endpoint=/api/v2/items?id=987654",
    "2027-01-01 12:34:58 ERROR connection reset by peer host=db01.internal.net:5432",
    "alpha beta gamma delta epsilon zeta eta theta iota kappa lambda mu nu xi",
    "contact: alice_smith@example.org or bob.jones99@mail.test.io for details",
    "hex values: 0xdeadbeef 0x12345678 0x00ff00aa 0xcafebabe 0xfeedface",
    "numbers: 3.14159 -42.0 100000 0.000125 9876543210 2.718281828",
    "path=/workspace/github/fakecc/src/codegen.c line=128"
};

static const char *pats[6] = {
    "[0-9]+\\.[0-9]+\\.[0-9]+\\.[0-9]+",
    "[a-zA-Z_][a-zA-Z0-9_]*=[0-9]+",
    "0x[0-9a-fA-F]+",
    "[a-zA-Z0-9_]+@[a-zA-Z0-9_]+\\.[a-z]+",
    "ERROR",
    "[0-9]+\\.[0-9]+"
};

int main(void) {
    unsigned int acc = 0;
    int it, p, l;
    for (it = 0; it < 2000; it++) {
        for (p = 0; p < 6; p++) {
            tinyregex.re_t re = tinyregex.re_compile(pats[p]);
            for (l = 0; l < 8; l++) {
                int mlen = 0;
                int pos = tinyregex.re_matchp(re, lines[l], &mlen);
                acc = acc * 131u + (unsigned int)(pos + 2) + (unsigned int)(mlen * 17);
            }
        }
    }
    runtime.printf("tinyregex %u\n", acc);
    return 0;
}
