/* Jump tables: a dense switch over (x & 15) becomes a bounds check plus
 * one indirect jump through a table, not a compare chain. */
package main;
import runtime;

enum { N = 20000000 };

static unsigned tbl[64];

__attribute__((noinline)) unsigned work(unsigned x) {
    unsigned acc = 0, i;
    for (i = 0; i < N; i++) {
        switch (x & 15u) {
            case 0: acc += tbl[i & 63u]; break;
            case 1: acc += 3u; break;
            case 2: acc += 5u; break;
            case 3: acc += 7u; break;
            case 4: acc += 11u; break;
            case 5: acc += 13u; break;
            case 6: acc += 17u; break;
            case 7: acc += 19u; break;
            case 8: acc += 23u; break;
            case 9: acc += 29u; break;
            case 10: acc += 31u; break;
            case 11: acc += 37u; break;
            case 12: acc += 41u; break;
            case 13: acc += 43u; break;
            case 14: acc += 47u; break;
            default: acc += 53u; break;
        }
        x += acc >> 3;
    }
    return acc;
}

int main(void) {
    unsigned i;
    for (i = 0; i < 64; i++)
        tbl[i] = i * 7u + 1u;
    runtime.printf("opt_jump_tables %u\n", work(12345u));
    return 0;
}
