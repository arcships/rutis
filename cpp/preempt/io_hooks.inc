// This slot belongs to the current coroutine. Once code observes thread
// identity it keeps its affinity through all later calls in this invocation.
__attribute__((noinline)) void __ftl_rutis_pin(void) {
  unsigned long* frame = __ftl_rutis_frame;
  if (frame) frame[6] = 1;
}
static __thread int (*__ftl_rutis_io)(int,void*,void*,int);
void __ftl_rutis_install(int (*io)(int,void*,void*,int), int (*position)(int,void*,void*,int,long)) {
  __ftl_rutis_io = io;
  __ftl_rutis_position = position;
}
unsigned __ftl_rutis_wait(void* h, unsigned ms) {
  if (__ftl_rutis_io && ms) {
    int r = __ftl_rutis_io(2,h,0,(int)ms);
    if (r != -2) return (unsigned)r;
  }
  __ftl_rutis_pin();
  return __k32_WaitForSingleObject(h,ms);
}
