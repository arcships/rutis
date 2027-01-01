// Included in FTLC's Windows runtime, before its signal interrupt entry.
// Only the calling worker can register. Its owner holds the scheduler
// mutex across each request and unregisters before allowing thread exit.
__thread void* volatile __ftl_rutis_frame;
__attribute__((noinline)) void __ftl_rutis_bind(void* frame) {
  __ftl_rutis_frame = frame;
}
struct __ftl_rutis_worker {
  unsigned tid;
  int pending;
  void (*tick)(void);
  int (*gate)(int);
  int (*sleep)(long);
};
static __thread struct __ftl_rutis_worker __ftl_rutis_self;
volatile unsigned long __ftl_rutis_pc[513] = {0, 1};
void* __ftl_rutis_register(void (*tick)(void), int (*gate)(int), int (*sleep)(long)) {
  __ftl_rutis_self.tid = __k32_GetCurrentThreadId();
  __ftl_rutis_self.tick = tick;
  __ftl_rutis_self.gate = gate;
  __ftl_rutis_self.sleep = sleep;
  return &__ftl_rutis_self;
}
int __ftl_rutis_sleep(long ns) {
  return __ftl_rutis_self.sleep ? __ftl_rutis_self.sleep(ns) : 0;
}
int __ftl_rutis_gate(int state) {
  return __ftl_rutis_self.gate ? __ftl_rutis_self.gate(state) : 0;
}
static int __ftl_rutis_allowed(unsigned long pc) {
  unsigned long n = __ftl_rutis_pc[0];
  if (n > 256) return 0;
  for (unsigned long i = 0; i < n; ++i)
    if (pc >= __ftl_rutis_pc[2*i+1] && pc < __ftl_rutis_pc[2*i+2]) return 1;
  return 0;
}
__attribute__((noinline)) long __ftl_host_interrupt(long) {
  if (__FTL_XCHG4(&__ftl_rutis_self.pending, 0)) {
    __ftl_rutis_self.tick();
    return 0;
  }
  return __ftl_win_deliver();
}
