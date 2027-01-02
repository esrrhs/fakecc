package nested_struct_pkg;

typedef struct Inner {
    int a;
    int b;
} Inner;

typedef struct Outer {
    Inner arr[2];
    Inner *ptr;
    int tag;
} Outer;

typedef Outer OuterAlias;

int sum_outer(const OuterAlias *o) {
    return o->arr[0].a + o->arr[1].b + o->ptr->a + o->ptr->b + o->tag;
}
