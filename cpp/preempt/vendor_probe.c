/* Build as an ordinary, separate Windows DLL. No FTLC or Rutis headers. */
#include <windows.h>
#include <stdint.h>
#define API __declspec(dllexport)

API int vendor_wait(HANDLE gate, DWORD caller, DWORD *actual) {
    *actual = GetCurrentThreadId();
    return WaitForSingleObject(gate, 12000) == WAIT_OBJECT_0 ? (*actual != caller ? 1 : 0) : -1;
}
API double vendor_mix(double x, int a, float y, uint64_t big, int b, double z,
                      const char *s, int c, int d, int e, int f, int g) {
    if (GetLastError()!=761 || big!=UINT64_C(0xabcdef1122334455) || !s || s[1]!='k') return -1;
    SetLastError(762);
    return (x+y+z)+(a+2*b+3*c+4*d+5*e+6*f+7*g);
}
API void vendor_store(int *out) { *out = 9; }
API float vendor_float(float n) { return n*1.5f; }
API uint64_t vendor_zero(void) {return UINT64_C(0xcafed00ddeadbeef);}

#include "rare_abi.h"

static unsigned next_gap(struct RareInput* p) {
    unsigned x=p->seed;
    x^=x<<13;
    x^=x>>17;
    x^=x<<5;
    p->seed=x;
    return 8192+(x&4095);
}

// Each invocation receives the same pointer. The DLL decides when to wait.
// Every call mutates the counter, so replay or lost calls are observable.
API uint32_t vendor_intermittent(struct RareInput *p) {
    unsigned i=++p->count;
    if (i==1) p->next=p->force_first ? 1 : next_gap(p);
    unsigned k=p->stalls;
    if (k && i==p->at[k-1]+1) p->after[k-1]=GetCurrentThreadId();
    if (k<4 && i+1==p->next) p->before[k]=GetCurrentThreadId();
    if (k<4 && i==p->next) {
        p->at[k]=i;
        p->tid[k]=GetCurrentThreadId();
        ++p->stalls;
        p->next+=next_gap(p);
        SetEvent(p->begin);
        Sleep(p->delay_ms);
        SetEvent(p->end);
    }
    return i;
}
