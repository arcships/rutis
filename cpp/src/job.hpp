#pragma once
#include <cstdint>
#include <string>
// A separate, non-inheritable kill-on-close job owns each child tree. The
// primary thread is suspended until assignment, including for the FTLC ABI.
#if defined(_WIN32) || defined(__ftl_windows__)
#ifdef __ftl_windows__
extern "C" {
void* job_new(void*,void*) __attribute__((import_module("kernel32.dll"),import_name("CreateJobObjectW")));
int job_configure(void*,unsigned,void*,unsigned) __attribute__((import_module("kernel32.dll"),import_name("SetInformationJobObject")));
int job_members(void*,unsigned,void*,unsigned,unsigned*) __attribute__((import_module("kernel32.dll"),import_name("QueryInformationJobObject")));
void* job_process(unsigned,int,unsigned) __attribute__((import_module("kernel32.dll"),import_name("OpenProcess")));
int job_path(void*,unsigned,unsigned short*,unsigned*) __attribute__((import_module("kernel32.dll"),import_name("QueryFullProcessImageNameW")));
unsigned job_system(unsigned short*,unsigned) __attribute__((import_module("kernel32.dll"),import_name("GetSystemDirectoryW")));
int job_add(void*,void*) __attribute__((import_module("kernel32.dll"),import_name("AssignProcessToJobObject")));
unsigned job_start(void*) __attribute__((import_module("kernel32.dll"),import_name("ResumeThread")));
}
#endif
namespace rutis::detail {
class ChildTree {
    void* handle=nullptr;
public:
    ChildTree() {
#ifdef __ftl_windows__
        // x64 JOBOBJECT_EXTENDED_LIMIT_INFORMATION, LimitFlags at byte 16.
        struct alignas(8) Limits { unsigned long long time[2]; unsigned flags; char rest[124]; };
        static_assert(sizeof(Limits)==144);
        Limits limits{{},0x2000,{}};
        handle=job_new(nullptr,nullptr);
        if (!handle || !job_configure(handle,9,&limits,sizeof(limits))) {
            if (handle) __k32_CloseHandle(handle);
#else
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags=JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        handle=CreateJobObjectW(nullptr,nullptr);
        if (!handle || !SetInformationJobObject(handle,JobObjectExtendedLimitInformation,&limits,sizeof(limits))) {
            if (handle) CloseHandle(handle);
#endif
            throw std::runtime_error("cannot create child process job");
        }
    }
    ChildTree(const ChildTree&)=delete;
    ChildTree& operator=(const ChildTree&)=delete;
    ~ChildTree() {
#ifdef __ftl_windows__
        __k32_CloseHandle(handle);
#else
        CloseHandle(handle);
#endif
    }
    // A headless debugger and its console/telemetry workers remain alive
    // after the application exits. An unknown image always counts as live.
    bool debugger_only(void* controller,unsigned long id) const {
        struct Members { unsigned assigned,listed; uintptr_t ids[32]; } members{};
#ifdef __ftl_windows__
        if (!job_members(handle,3,&members,sizeof(members),nullptr)) return false;
        using Char=unsigned short;
        using Size=unsigned;
#else
        if (!QueryInformationJobObject(handle,JobObjectBasicProcessIdList,&members,sizeof(members),nullptr)) return false;
        using Char=wchar_t;
        using Size=DWORD;
#endif
        if (members.listed!=members.assigned || members.listed>32) return false;
        Char buffer[2048];
        auto path=[&](void* process) -> std::u16string {
            Size n=2048;
#ifdef __ftl_windows__
            if (!job_path(process,0,buffer,&n)) return {};
#else
            if (!QueryFullProcessImageNameW(process,0,buffer,&n)) return {};
#endif
            return {buffer,buffer+n};
        };
        auto debugger=path(controller);
#ifdef __ftl_windows__
        auto n=job_system(buffer,2048);
#else
        auto n=GetSystemDirectoryW(buffer,2048);
#endif
        if (!n || n>=2048 || debugger.empty()) return false;
        std::u16string console(buffer,buffer+n);
        console+=u"\\conhost.exe";
        auto lower=[](std::u16string& s) {
            for (auto& c:s) if (c>=u'A' && c<=u'Z') c+=u'a'-u'A';
        };
        lower(console);
        lower(debugger);
        for (unsigned i=0;i<members.listed;++i) {
            auto pid=static_cast<unsigned>(members.ids[i]);
            if (pid==id) continue;
#ifdef __ftl_windows__
            auto process=job_process(0x1000,0,pid);
#else
            auto process=OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION,FALSE,pid);
#endif
            if (!process) return false;
            auto image=path(process);
#ifdef __ftl_windows__
            __k32_CloseHandle(process);
#else
            CloseHandle(process);
#endif
            lower(image);
            if (image!=debugger && image!=console) return false;
        }
        return true;
    }
    void start(void* process,void* thread) {
#ifdef __ftl_windows__
        bool ok=job_add(handle,process) && job_start(thread)!=0xffffffffu;
        __k32_CloseHandle(thread);
        if (!ok) {
            __k32_TerminateProcess(process,1);
            __k32_CloseHandle(process);
#else
        bool ok=AssignProcessToJobObject(handle,process) && ResumeThread(thread)!=DWORD(-1);
        CloseHandle(thread);
        if (!ok) {
            TerminateProcess(process,1);
            CloseHandle(process);
#endif
            throw std::runtime_error("cannot supervise child process");
        }
    }
};
} // namespace rutis::detail
#endif
