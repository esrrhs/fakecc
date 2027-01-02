// expect: 0
// Recursive switch dispatch returns base cases before or after building a frame.
package main;

typedef struct Tree {
    int kind;
    double value;
    int count;
    volatile int flag;
    struct Tree *left;
    struct Tree *right;
} Tree;

__attribute__((noinline)) static double sum(Tree *t) {
    if (!t) return 0.0;
    switch (t->kind & 15) {
    case 0: return t->value;
    case 1: return t->left->value;
    case 2: return sum(t->left) + sum(t->right);
    case 3: return sum(t->left) - sum(t->right);
    case 4: return sum(t->left) * 2.0;
    case 5: return 3.5;
    case 6: return sum(t->right) + 1.0;
    case 7: return (double)t->count;
    default: return -100.0;
    }
}

__attribute__((noinline)) static int counts(Tree *t, int extra) {
    switch (t->kind) {
    case 3: return t->count;
    case 4: return counts(t->left, extra) + counts(t->right, extra) + extra;
    case 5: return counts(t->left, extra) - 1;
    case 6: return counts(t->right, extra) + 2;
    case 7: return counts(t->left, extra) * 2;
    case 8: return 9;
    default: return -1;
    }
}

int main(void) {
    Tree a = {0, 2.0, 4, 1, 0, 0};
    Tree b = {1, 0.0, 3, 1, &a, 0};
    Tree c = {2, 0.0, 0, 1, &a, &b};
    Tree d = {5, 0.0, 0, 1, 0, 0};
    Tree e = {3, 0.0, 0, 1, &c, &d};
    if (sum(0) != 0.0) return 1;
    if (sum(&a) != 2.0) return 2;
    if (sum(&b) != 2.0) return 3;
    if (sum(&c) != 4.0) return 4;
    if (sum(&d) != 3.5) return 5;
    if (sum(&e) != 0.5) return 6;
    if (counts(&a, 2) != -1) return 7;
    a.kind = 4;
    b.kind = 3;
    d.kind = 3;
    d.count = 3;
    a.left = &b;
    a.right = &d;
    if (counts(&a, 2) != 8) return 8;
    a.kind = 3;
    if (counts(&a, 2) != 4) return 9;
    return 0;
}
