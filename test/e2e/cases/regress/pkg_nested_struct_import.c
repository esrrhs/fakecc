// expect: 55
// Regression test for src/pkg.c + src/parser.c recursive nested struct import.
// Importing Outer / OuterAlias from another package must recursively clone
// referenced struct definitions (Inner via array and pointer fields) so field
// accesses resolve in the importer's translation unit.
package main;
import nested_struct_pkg;

int main(void) {
    nested_struct_pkg.Inner extra;
    extra.a = 11;
    extra.b = 12;

    nested_struct_pkg.OuterAlias o;
    o.arr[0].a = 5;
    o.arr[0].b = 6;
    o.arr[1].a = 7;
    o.arr[1].b = 8;
    o.ptr = &extra;
    o.tag = 19;

    int s1 = o.arr[0].a + o.arr[1].b + o.ptr->a + o.ptr->b + o.tag; /* 55 */
    int s2 = nested_struct_pkg.sum_outer(&o);                        /* 55 */
    if (s1 != s2) return 1;
    return s1;
}
