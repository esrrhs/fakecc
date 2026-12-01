// expect: 0
// struct pkg.Name and typedef pkg.Alias are types: parameters, returns,
// static locals, and struct fields.
package use;
import pkg;
struct Box { struct pkg.Name inner; pkg.Alias copy; };
struct pkg.Name id(struct pkg.Name s) { return s; }
pkg.Alias alias_id(pkg.Alias s) { return s; }
int use_it(void) {
    static struct pkg.Name local = { 4 };
    struct Box b;
    b.inner = id(local);
    b.copy = alias_id(b.inner);
    return b.copy.n == 4 ? 0 : 1;
}
int main(void) { return use_it(); }
