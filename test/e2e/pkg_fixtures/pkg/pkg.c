package pkg;
struct Name { long long n; };
typedef struct Name Alias;
struct Name make(long long n) {
    struct Name r;
    r.n = n;
    return r;
}
