// Private FTLC Windows runtime.  The worker installs this hook on its own TLS.
// op 0/1 pipe read/write, 2/3 disk read/write, 4 seek, 5 resolve,
// 6 connect, 7 accept, 8 append, 15/16 inherited synchronous pipe read/write.
static __thread long (*__ftl_rutis_ext)(int,void*,void*,long,long);
void __ftl_rutis_extend(long (*fn)(int,void*,void*,long,long)) { __ftl_rutis_ext=fn; }

void* __k32_CreateNamedPipeA(const char*,unsigned,unsigned,unsigned,unsigned,unsigned,unsigned,void*);
void* __k32_CreateFileA(const char*,unsigned,unsigned,void*,unsigned,unsigned,void*);
int __k32_GetOverlappedResult(void*,void*,unsigned*,int);

// CreatePipe does not support OVERLAPPED. Use a first-instance, local,
// single-client byte pipe. The ordinary descriptor API stays unchanged.
static int __ftl_rutis_pipe(void** r,void** w) {
  char name[96];
  unsigned long nonce[2];
  if (__FTL_NR_getrandom((long)nonce,16,0,0,0,0)!=16) return 0;
  sprintf(name,"\\\\.\\pipe\\ftlc-%08x-%016lx%016lx",__k32_GetCurrentProcessId(),nonce[0],nonce[1]);
  *r=__k32_CreateNamedPipeA(name,0x40080001,8,1,65536,65536,0,0);
  if (*r==(void*)-1L) return 0;
  *w=__k32_CreateFileA(name,0x40000000,0,0,3,0x40000000,0);
  if (*w==(void*)-1L) { __k32_CloseHandle(*r); return 0; }
  return 1;
}
static long __ftl_rutis_pipe_io(void* h,void* buf,unsigned n,int write) {
  long v=__ftl_rutis_ext ? __ftl_rutis_ext(write,h,buf,n,0) : -2;
  if (v==-2) {
    // A non-fiber caller still needs an OVERLAPPED for this descriptor.
    struct __ftl_win_overlapped o={0,0,0,__k32_CreateEventW(0,1,0,0)};
    if (!o.event) return __ftl_win_fail();
    unsigned got=0;
    int ok=write ? __k32_WriteFile(h,buf,n,&got,&o) : __k32_ReadFile(h,buf,n,&got,&o);
    if (!ok && __k32_GetLastError()==997) ok=__k32_GetOverlappedResult(h,&o,&got,1);
    unsigned e=ok ? 0 : __k32_GetLastError();
    __k32_CloseHandle(o.event);
    if (!e) return got;
    if (e==109 || e==232 || e==233) return write ? (raise(13),-32) : 0;
    return __ftl_win_errno(e);
  }
  if (v>=0) return v;
  unsigned e=__k32_GetLastError();
  if (e==109 || e==232 || e==233) return write ? (raise(13),-32) : 0;
  return __ftl_win_errno(e);
}
