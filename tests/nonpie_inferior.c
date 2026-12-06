volatile int unwind_value = 3;

__attribute__((noinline)) int UnwindLeaf(void) { return unwind_value; }
__attribute__((noinline)) int UnwindCaller(void) { return UnwindLeaf() + 1; }

int main(void) { return UnwindCaller() + 3; }
