// expect_error
// A broken vector_size expression (`long.` is not an expression) is diagnosed
// from inside the function-definition lookahead.  is_type_start used to keep
// reporting the same `long` after that error, and advance() would not move,
// so the K&R scan spun until the fuzzer's unit timeout (fuzz_compile, macOS).
package main;
void f(void) {
  extern void g(int x) __attribute__((vector_size(87 * sizeDf(long.))));
}
