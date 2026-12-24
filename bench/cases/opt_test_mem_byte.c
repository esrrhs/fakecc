/* Byte bit-test via CBR: (bits[i>>3] & (1u<<(i&7))) != 0
 * → test %regb, mem like gcc -O1 sieve is_prime. */
package main;
import runtime;

enum { NBITS = 1 << 22 };
static unsigned char bits[(NBITS + 7) / 8];

int main(void) {
    unsigned i;
    unsigned long long sum = 0;
    for (i = 0; i < (NBITS + 7) / 8; i++)
        bits[i] = (unsigned char)(0xa5u ^ (unsigned char)i);
    for (i = 2; i * i < NBITS; i++) {
        if ((bits[i >> 3] & (unsigned char)(1u << (i & 7))) == 0)
            continue;
        sum += i;
        {
            unsigned j;
            for (j = i * i; j < NBITS; j += i)
                bits[j >> 3] = (unsigned char)(bits[j >> 3]
                    & (unsigned char)~(1u << (j & 7)));
        }
    }
    for (i = 2; i < NBITS; i++) {
        if ((bits[i >> 3] & (unsigned char)(1u << (i & 7))) == 0)
            continue;
        sum += i;
    }
    runtime.printf("opt_test_mem_byte %llu\n", sum);
    return 0;
}
