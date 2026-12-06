// Freestanding so the static launch test does not require static libc.
__attribute__((naked, noreturn)) void _start(void) {
  __asm__("mov $60, %eax\nmov $7, %edi\nsyscall");
}
