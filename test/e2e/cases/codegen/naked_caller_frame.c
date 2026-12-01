// The inline asm uses the SysV first-argument register (%edi), not the
// Windows x64 ABI register (%ecx).
// unsupported_on: darwin-arm64 windows-x86_64
// expect: 0
/* A naked function must not spill its argument through the caller's %rbp.
 * The spill used to overwrite `local` and this program returned 2. */
package main;

__attribute__((naked)) int raw(int x) {
    __asm__ volatile("mov %edi, %eax; ret");
}

int main(void) {
    int local = 0x11111111;
    int r = raw(7);
    if (local != 0x11111111) return 2;
    return r == 7 ? 0 : 1;
}
