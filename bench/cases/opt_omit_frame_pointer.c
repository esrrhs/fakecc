/* omit-frame-pointer: leaf-like body with no spills should not set up %rbp. */
package main;
import runtime;

enum { N = 30000000 };

int main(void) {
    unsigned i, acc = 0;
    for (i = 0; i < N; i++)
        acc = acc * 1664525u + 1013904223u + i;
    runtime.printf("opt_omit_frame_pointer %u\n", acc);
    return 0;
}
