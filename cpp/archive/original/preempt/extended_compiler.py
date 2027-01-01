"""Additional Windows I/O and typed native-call lowering for automatic builds."""
from pathlib import Path

HERE = Path(__file__).resolve().parent


def patch(src, change):
    win = src/"rt/os/windows.c"
    change(win, "static __thread int (*__ftl_rutis_position)",
           (HERE/"extended_runtime.inc").read_text(encoding="utf8")+"\nstatic __thread int (*__ftl_rutis_position)")
    change(win,"int kind, flags, cloexec, started; };",
           "int kind, flags, cloexec, started; void* async_file; void* async_event; };")
    change(win,"  if (was.kind && !others) __ftl_win_drop(was.h, was.kind);",
           """  if (was.kind && was.async_file) __k32_CloseHandle(was.async_file);
  if (was.kind && was.async_event) __k32_CloseHandle(was.async_event);
  if (was.kind && !others) __ftl_win_drop(was.h, was.kind);""")
    # started is directory enumeration state for directories only. Value 2
    # on a pipe tags our private overlapped pair, including dup/fcntl aliases.
    change(win, "  if (fd >= __ftl_win_fd_end && fd < __FTL_FDS)", """  if (kind==__FTL_PIPE && fd<__FTL_FDS)
    for (int i=0;i<__ftl_win_fd_end;i++)
      if (__ftl_win_fds[i].kind==__FTL_PIPE && __ftl_win_fds[i].h==h && __ftl_win_fds[i].started==2)
        __ftl_win_fds[fd].started=2;
  if (fd >= __ftl_win_fd_end && fd < __FTL_FDS)""")
    change(win, "  if (!__k32_CreatePipe(&r, &w, 0, 65536)) return __ftl_win_fail();",
           """  int async_pair=!(flags & 04000) && __ftl_rutis_pipe(&r,&w);
  if (!async_pair && !__k32_CreatePipe(&r, &w, 0, 65536)) return __ftl_win_fail();""")
    change(win, "  if (flags & 04000) __ftl_win_nonblock(&__ftl_win_fds[b], 1);",
           """  if (async_pair) __ftl_win_fds[a].started=__ftl_win_fds[b].started=2;
  if (flags & 04000) __ftl_win_nonblock(&__ftl_win_fds[b], 1);""")
    for kind,op in [('read',0),('write',1)]:
        marker = "  struct __ftl_win_overlapped o = {0, 0, off, 0};"
        start = f"static long __ftl_win_{kind}(long fd, long p, long n, long off) {{"
        original = start+win.read_text(encoding="utf8").split(start,1)[1].split(marker,1)[0]
        code = f"""  if (f->kind==__FTL_PIPE && f->started==2)
    return __ftl_rutis_pipe_io(f->h,(void*)p,__ftl_win_len(n),{op});
  if (f->kind==__FTL_PIPE && !(f->flags & 04000) && __ftl_rutis_ext) {{
    long value=__ftl_rutis_ext({15+op},f->h,(void*)p,__ftl_win_len(n),0);
    if (value>=0) return value;
    if (value==-1) {{
      unsigned e=__k32_GetLastError();
      if (e==109 || e==232 || e==233) return {"(raise(13),-32)" if op else "0"};
      return __ftl_win_errno(e);
    }}
  }}
  if (off<0 && f->kind==__FTL_FILE && __ftl_rutis_ext) {{
    long state[3]={{(long)&f->async_file, f->flags & 3, (long)&f->async_event}};
    long value=__ftl_rutis_ext({"append ? 8 : 3" if op else "2"},f->h,(void*)p,__ftl_win_len(n),(long)state);
    if (value!=-2) return value<0 ? __ftl_win_fail() : value;
  }}
"""
        change(win, original+marker, original+code+marker)
    marker="  return __k32_SetFilePointerEx(f->h, off, &to, (unsigned)whence) ? to : __ftl_win_fail();"
    change(win, marker, """  if (__ftl_rutis_ext) {
    long result=__ftl_rutis_ext(4,f->h,0,off,whence);
    if (result!=-2) return result<0 ? __ftl_win_fail() : result;
  }
"""+marker)
    change(win,"  if (!__ftl_win_start_sockets() || __ws2_getaddrinfo(name, 0, &hints, &list)) return 0;",
           """  if (!__ftl_win_start_sockets()) return 0;
  if (__ftl_rutis_ext) {
    long args[3]={(long)out,(long)fams,max};
    long count=__ftl_rutis_ext(5,(void*)name,args,hints.family,0);
    if (count!=-2) return (int)count;
  }
  if (__ws2_getaddrinfo(name, 0, &hints, &list)) return 0;""")
    change(win,"  if (!__ws2_connect(s, b, k)) return 0;",
           """  if (__ftl_rutis_ext && !(f->flags & 04000)) {
    long result=__ftl_rutis_ext(6,f->h,b,k,0);
    if (result!=-2) return result<0 ? __ftl_win_sock_err() : 0;
  }
  if (!__ws2_connect(s, b, k)) return 0;""")
    change(win,"  unsigned long c = __ws2_accept(s, b, &k);",
           """  long result=__ftl_rutis_ext && !(f->flags & 04000) ?
      __ftl_rutis_ext(7,f->h,b,(long)&k,0) : -2;
  unsigned long c = result==-2 ? __ws2_accept(s, b, &k) : (unsigned long)result;""")
    # Only substitute imports with known DLL, export name and ABI.
    lower = src/"ir/lower.cpp"
    change(lower,'target=rutis_hook("__ftl_rutis_wait");',
           '{ rutis_pin(); target=rutis_hook("rutis_handle_wait"); }')
    swaps = [
        ("kernel32.dll","ReadFile","rutis_read_file","88488",4),
        ("kernel32.dll","WriteFile","rutis_write_file","88488",4),
        ("kernel32.dll","ReleaseMutex","rutis_release_mutex","8",4),
        ("kernel32.dll","AcquireSRWLockExclusive","rutis_lock_ex","8",0),
        ("kernel32.dll","AcquireSRWLockShared","rutis_lock_sh","8",0),
        ("kernel32.dll","ReleaseSRWLockExclusive","rutis_release_ex","8",0),
        ("kernel32.dll","ReleaseSRWLockShared","rutis_release_sh","8",0),
        ("kernel32.dll","EnterCriticalSection","rutis_enter_cs","8",0),
        ("kernel32.dll","LeaveCriticalSection","rutis_leave_cs","8",0),
        ("kernel32.dll","TryEnterCriticalSection","rutis_try_cs","8",4),
        ("winsqlite3.dll","sqlite3_exec","rutis_sql_exec","88888",4),
        ("winsqlite3.dll","sqlite3_step","rutis_sql_step","8",4),
    ]
    code = ""
    for dll,api,hook,widths,ret in swaps:
        result = f"target->ty->base->size=={ret}" if ret else "target->ty->base->kind==TypeKind::Void"
        args = " && ".join(f"target->ty->params[{k}]->size=={w}" for k,w in enumerate(widths))
        code+=f'''                        else if ((dll=="{dll}" || dll=="{dll.upper()}") && api=="{api}"
                            && target->ty->params.size()=={len(widths)} && {result} && {args}) {{
                            rutis_pin();
                            target=rutis_hook("{hook}");
                        }}
'''
    change(lower,"                        else rutis_pin();",code+"                        else rutis_pin();")
    # Dispatcher functions are defined in the scheduler, not plugin code.
    change(lower, 'f->rutis_user=!path.starts_with', 'f->rutis_user=!path.ends_with("/extended.inc") && !path.starts_with')
    posix = src/"rt/runtime/threads.c"
    raw = posix.read_text(encoding="utf8")
    section = raw[raw.index("int pthread_mutex_lock("):raw.index("int pthread_mutex_destroy(")]
    change(posix,section,"""void* __ftl_rutis_owner(void);
int __ftl_rutis_gate(int);
static void __ftl_rutis_take(pthread_mutex_t* m) {
  while (!__ftl_mutex_trylock(&m->__lock))
    if (!__ftl_rutis_gate(0)) { __ftl_mutex_lock(&m->__lock); break; }
}
"""+section.replace("__ftl_gettid()", "__ftl_rutis_owner()")
             .replace("__ftl_mutex_lock(&m->__lock);","__ftl_rutis_take(m);"))
    change(posix, "if (m->__kind == 2 && m->__owner == (long)__ftl_gettid()) return 35;",
           "if (m->__kind == 2 && m->__owner == (long)__ftl_rutis_owner()) return 35;")
    threads = src/"rt/prelude/threads.hpp"
    change(threads,"    __ftl_rutis_pin(); void* me = __ftl_self_tp();\n    if (__ftl_aload(&__owner) != me) {\n      __ftl_mutex_lock(&__s);",
           """    __ftl_rutis_pin(); void* me = __ftl_rutis_owner();
    if (__ftl_aload(&__owner) != me) {
      while (!__ftl_mutex_trylock(&__s))
        if (!__ftl_rutis_gate(0)) { __ftl_mutex_lock(&__s); break; }""")
    change(threads,"    __ftl_rutis_pin(); void* me = __ftl_self_tp();",
           "    __ftl_rutis_pin(); void* me = __ftl_rutis_owner();")
    change(threads, "    void* me = __ftl_self_tp();", "    void* me = __ftl_rutis_owner();")
    change(win,"static __thread int (*__ftl_rutis_io)", """void* __ftl_rutis_owner(void) {
  return __ftl_rutis_frame ? __ftl_rutis_frame : __ftl_self_tp();
}
static __thread int (*__ftl_rutis_io)""")
