// expect: 42
// Regression test for src/ir.c ST_BLOCK symbol-table scope pop.
// Without restoring st->len at block exit, inner-block declarations leaked
// into the enclosing scope and shadowed outer variables or collided with
// sibling blocks.
package main;

int main(void) {
    int x = 10;
    int sum = 0;
    {
        int x = 25;
        int t = 3;
        sum += x + t; /* 28 */
    }
    {
        double t = 4.0;
        sum += (int)t; /* 32 */
    }
    /* Outer x must still be 10, not 25. */
    sum += x; /* 42 */
    return sum;
}
