/* Jump threading across correlated branches. */
package main;
import runtime;

enum { N = 20000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++) {
        unsigned x = i & 3u;
        if (x == 1u) {
            if (x != 0u) /* threadable */
                acc += 3u;
            else
                acc += 9u;
        } else {
            acc += x;
        }
    }
    runtime.printf("opt_thread %u\n", acc);
    return 0;
}
