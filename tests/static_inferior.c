// Freestanding so the static launch test does not require static libc.
__attribute__((naked, noreturn)) void _start(void) {
#if defined(__aarch64__)
  __asm__("mov x8, #93\nmov x0, #7\nsvc #0");
#else
  __asm__("mov $60, %eax\nmov $7, %edi\nsyscall");
#endif
}
