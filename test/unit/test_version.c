#include "fakecc/pkg.h"
#include "test_framework.h"

#include <stdlib.h>
#include <string.h>

/* Parsing and canonical spelling. */
static void test_semver_parse(void) {
    PkgVersion v;
    T_ASSERT_EQ_INT(pkg_version_parse("v1.2.3", &v), 0);
    T_ASSERT(v.major == 1 && v.minor == 2 && v.patch == 3);
    T_ASSERT(v.pre == NULL);
    T_ASSERT(v.incompatible == 0);
    pkg_version_free(&v);

    T_ASSERT_EQ_INT(pkg_version_parse("v1", &v), 0);
    T_ASSERT(v.major == 1 && v.minor == 0 && v.patch == 0);
    pkg_version_free(&v);

    T_ASSERT_EQ_INT(pkg_version_parse("v1.2.3-rc.1", &v), 0);
    T_ASSERT_STR_EQ(v.pre, "rc.1");
    pkg_version_free(&v);

    T_ASSERT_EQ_INT(pkg_version_parse("v2.0.0+incompatible", &v), 0);
    T_ASSERT(v.incompatible == 1);
    pkg_version_free(&v);

    T_ASSERT(pkg_version_parse("1.2.3", &v) != 0);       /* no leading v */
    T_ASSERT(pkg_version_parse("v1..2", &v) != 0);
    T_ASSERT(pkg_version_parse("v1.2.3-", &v) != 0);
    T_ASSERT(pkg_version_parse("v1.2.3-a..b", &v) != 0);
    T_ASSERT(pkg_version_parse("master", &v) != 0);
    T_ASSERT(pkg_version_parse("", &v) != 0);
}

/* The total order semver defines, which MVS takes the maximum of. */
static void test_semver_order(void) {
    static const char *const order[] = {
        "v1.0.0-alpha", "v1.0.0-alpha.1", "v1.0.0-alpha.beta",
        "v1.0.0-beta", "v1.0.0-beta.2", "v1.0.0-beta.11",
        "v1.0.0-rc.1", "v1.0.0", "v1.0.0+incompatible",
        "v1.0.1", "v1.1.0", "v1.2.0", "v2.0.0"
    };
    size_t n = sizeof order / sizeof *order;
    for (size_t i = 0; i + 1 < n; i++) {
        PkgVersion a, b;
        T_ASSERT_EQ_INT(pkg_version_parse(order[i], &a), 0);
        T_ASSERT_EQ_INT(pkg_version_parse(order[i + 1], &b), 0);
        T_ASSERT(pkg_version_cmp(&a, &b) < 0);
        T_ASSERT(pkg_version_cmp(&b, &a) > 0);
        T_ASSERT(pkg_version_cmp(&a, &a) == 0);
        pkg_version_free(&a);
        pkg_version_free(&b);
    }
    /* Numeric identifiers sort numerically, not textually. */
    PkgVersion v9, v10;
    pkg_version_parse("v1.0.0-rc.9", &v9);
    pkg_version_parse("v1.0.0-rc.10", &v10);
    T_ASSERT(pkg_version_cmp(&v9, &v10) < 0);
    pkg_version_free(&v9);
    pkg_version_free(&v10);
}

/* v1 / v1.2 are normalised to the canonical three-part form; branch names
 * are rejected because a module requirement needs an orderable version. */
static void test_canonical(void) {
    char *s = pkg_version_normalize("v1");
    T_ASSERT(s != NULL && strcmp(s, "v1.0.0") == 0);
    free(s);
    s = pkg_version_normalize("v1.2");
    T_ASSERT(s != NULL && strcmp(s, "v1.2.0") == 0);
    free(s);
    T_ASSERT(pkg_version_normalize("main") == NULL);
    T_ASSERT(pkg_version_normalize("HEAD") == NULL);
    T_ASSERT_EQ_INT(pkg_version_is_canonical("v1.2.3"), 1);
    T_ASSERT_EQ_INT(pkg_version_is_canonical("v1.0.0-rc.1"), 1);
    T_ASSERT_EQ_INT(pkg_version_is_canonical("v1.2"), 0);
}

/* Major-version suffixes are part of the module path, so c and c/v2 are
 * different modules that can coexist in one build list. */
static void test_major_suffix(void) {
    T_ASSERT_EQ_INT(pkg_module_major("example.com/c"), 0);
    T_ASSERT_EQ_INT(pkg_module_major("example.com/c/v2"), 2);
    T_ASSERT_EQ_INT(pkg_module_major("example.com/c/v10"), 10);
    T_ASSERT_EQ_INT(pkg_module_major("example.com/c/v1"), 0);
    T_ASSERT_EQ_INT(pkg_module_major("example.com/c/vX"), 0);
    T_ASSERT_EQ_INT(pkg_module_major("example.com/c/v2/x"), 0);

    char *r = pkg_module_repo_path("example.com/c/v2");
    T_ASSERT(r != NULL && strcmp(r, "example.com/c") == 0);
    free(r);
    r = pkg_module_repo_path("example.com/c");
    T_ASSERT(r != NULL && strcmp(r, "example.com/c") == 0);
    free(r);
}

/* Strict semver, as Go applies it to module versions. */
static void test_strict_versions(void) {
    PkgVersion v;
    T_ASSERT(pkg_version_parse("v1.02.0", &v) != 0);    /* leading zero */
    T_ASSERT(pkg_version_parse("v01.2.3", &v) != 0);
    T_ASSERT(pkg_version_parse("v1.2.3+build", &v) != 0);  /* only +incompatible */
    T_ASSERT(pkg_version_parse("v1.2.3+incompatible", &v) == 0);
    pkg_version_free(&v);

    char *n = pkg_version_normalize("v1.02.0");
    T_ASSERT(n == NULL);
    n = pkg_version_normalize("v1.2.3+build");
    T_ASSERT(n == NULL);

    /* Pseudo-versions pin a commit: v1.2.4-0.<stamp>-<hash> sits between
     * the release it follows and the next release. */
    T_ASSERT_EQ_INT(pkg_version_parse("v1.2.4-0.20240102030405-abcdef123456",
                                      &v), 0);
    pkg_version_free(&v);
    PkgVersion a, b, c;
    pkg_version_parse("v1.2.3", &a);
    pkg_version_parse("v1.2.4-0.20240102030405-abcdef123456", &b);
    pkg_version_parse("v1.2.4", &c);
    T_ASSERT(pkg_version_cmp(&a, &b) < 0);
    T_ASSERT(pkg_version_cmp(&b, &c) < 0);
    pkg_version_free(&a);
    pkg_version_free(&b);
    pkg_version_free(&c);
    T_ASSERT_EQ_INT(pkg_version_is_canonical(
                        "v1.2.4-0.20240102030405-abcdef123456"), 1);
}

int main(void) {
    test_semver_parse();
    test_semver_order();
    test_canonical();
    test_major_suffix();
    test_strict_versions();
    return t_finalize();
}
