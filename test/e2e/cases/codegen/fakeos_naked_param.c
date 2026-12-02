// unsupported_on: darwin-arm64 windows-x86_64
// expect: 0
// naked must not spill the argument through the caller's %rbp, and must
// not append instructions after the user's ret.
package main;
__attribute__((naked)) int raw(int x) {
    __asm__ volatile("mov %edi, %eax");
    __asm__ volatile("ret");
}
__attribute__((naked)) void t(void) {
    __asm__ volatile("rdtsc");
    __asm__ volatile("ret");
}
int main(void) {
    int local = 0x11111111;
    int r = raw(7);
    if (local != 0x11111111) return 2;
    return r == 7 ? 0 : 1;
}
