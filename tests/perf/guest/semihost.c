static int semihost(int op, void* argument) {
  register int r0 __asm__("r0") = op;
  register void* r1 __asm__("r1") = argument;
  __asm__ volatile("svc 0x123456" : "+r"(r0) : "r"(r1) : "memory");
  return r0;
}

void semihost_write0(const char* text) { semihost(0x04, (void*)(text)); }
