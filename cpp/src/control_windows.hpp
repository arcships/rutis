#pragma once
#ifdef __ftl_windows__
// The pinned FTLC SDK supplies POSIX headers. Import the same Win64 APIs
// used by the CMake target, with no CRT or other helper DLL.
namespace rutis::control {
using DWORD=unsigned;
using HANDLE=void*;
struct SECURITY_ATTRIBUTES { DWORD nLength; void* lpSecurityDescriptor; int bInheritHandle; };
struct WIN32_FIND_DATAA { DWORD info[11]; char cFileName[260]; char rest[16]; };
#define CTL_KERNEL(name) __attribute__((import_module("kernel32.dll"),import_name(#name)))
#define CTL_SEC(name) __attribute__((import_module("advapi32.dll"),import_name(#name)))
extern "C" {
HANDLE GetCurrentProcess() CTL_KERNEL(GetCurrentProcess);
DWORD GetCurrentProcessId() CTL_KERNEL(GetCurrentProcessId);
DWORD GetLastError() CTL_KERNEL(GetLastError);
int CloseHandle(HANDLE) CTL_KERNEL(CloseHandle);
void* LocalFree(void*) CTL_KERNEL(LocalFree);
HANDLE FindFirstFileA(const char*,WIN32_FIND_DATAA*) CTL_KERNEL(FindFirstFileA);
int FindNextFileA(HANDLE,WIN32_FIND_DATAA*) CTL_KERNEL(FindNextFileA);
int FindClose(HANDLE) CTL_KERNEL(FindClose);
HANDLE CreateNamedPipeA(const char*,DWORD,DWORD,DWORD,DWORD,DWORD,DWORD,SECURITY_ATTRIBUTES*) CTL_KERNEL(CreateNamedPipeA);
int ConnectNamedPipe(HANDLE,void*) CTL_KERNEL(ConnectNamedPipe);
int ReadFile(HANDLE,void*,DWORD,DWORD*,void*) CTL_KERNEL(ReadFile);
int WriteFile(HANDLE,const void*,DWORD,DWORD*,void*) CTL_KERNEL(WriteFile);
HANDLE CreateFileA(const char*,DWORD,DWORD,void*,DWORD,DWORD,HANDLE) CTL_KERNEL(CreateFileA);
int GetNamedPipeServerProcessId(HANDLE,DWORD*) CTL_KERNEL(GetNamedPipeServerProcessId);
int SetNamedPipeHandleState(HANDLE,DWORD*,DWORD*,DWORD*) CTL_KERNEL(SetNamedPipeHandleState);
int OpenProcessToken(HANDLE,DWORD,HANDLE*) CTL_SEC(OpenProcessToken);
int GetTokenInformation(HANDLE,int,void*,DWORD,DWORD*) CTL_SEC(GetTokenInformation);
int ConvertSidToStringSidA(void*,char**) CTL_SEC(ConvertSidToStringSidA);
int ConvertStringSecurityDescriptorToSecurityDescriptorA(const char*,DWORD,void**,DWORD*) CTL_SEC(ConvertStringSecurityDescriptorToSecurityDescriptorA);
DWORD GetSecurityInfo(HANDLE,int,DWORD,void**,void**,void**,void**,void**) CTL_SEC(GetSecurityInfo);
}
#undef CTL_KERNEL
#undef CTL_SEC
constexpr int TokenUser=1,SE_KERNEL_OBJECT=6;
}
#else
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <sddl.h>
#include <aclapi.h>
#endif

namespace rutis::control {
inline unsigned pid() { return GetCurrentProcessId(); }
inline bool invalid(HANDLE h) {return !h || h==reinterpret_cast<HANDLE>(intptr_t(-1));}
class Stream {
    HANDLE handle_=nullptr;
public:
    Stream()=default;
    explicit Stream(HANDLE h):handle_(h) {}
    ~Stream() { if (!invalid(handle_)) CloseHandle(handle_); }
    Stream(const Stream&)=delete;
    Stream& operator=(const Stream&)=delete;
    Stream(Stream&& other) noexcept : handle_(other.handle_) {other.handle_=nullptr;}
    explicit operator bool() const {return !invalid(handle_);}
    HANDLE native() const {return handle_;}
    int read(char* data,size_t size) {
        DWORD n=0;
        if (!ReadFile(handle_,data,static_cast<DWORD>(size),&n,nullptr))
            return GetLastError()==232?0:-1; // ERROR_NO_DATA on a nonblocking pipe
        return static_cast<int>(n);
    }
    int write(const char* data,size_t size) {
        DWORD n=0;
        if (!WriteFile(handle_,data,static_cast<DWORD>(size),&n,nullptr)) return -1;
        return static_cast<int>(n);
    }
};
class Endpoint {
    struct Local {
        void* value=nullptr;
        ~Local() {if (value) LocalFree(value);}
    };
    static std::string sid(void* value) {
        char* text=nullptr;
        if (!value || !ConvertSidToStringSidA(value,&text)) throw std::runtime_error("cannot resolve control user");
        Local cleanup{text};
        return text;
    }
    static std::string user() {
        HANDLE handle=nullptr;
        if (!OpenProcessToken(GetCurrentProcess(),8,&handle)) throw std::runtime_error("cannot identify control user");
        Stream token(handle);
        DWORD size=0;
        alignas(8) unsigned char data[512]{};
        if (!GetTokenInformation(handle,TokenUser,data,sizeof(data),&size))
            throw std::runtime_error("cannot inspect control user");
        void* p=nullptr;
        std::memcpy(&p,data,sizeof(p));
        return sid(p);
    }
    static std::string prefix(const std::string& key) {return "rutis-"+user()+"-"+key+"-";}
    static std::string pipe(const std::string& name) {return "\\\\.\\pipe\\"+name;}
    std::string name_;
    Local descriptor_;
    HANDLE listener_=nullptr;
    void listen(bool first) {
        SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES),descriptor_.value,0};
        // Duplex byte stream. Reject remote clients, never wait, existing
        // servers cannot share the first instance. No inheritable handles.
        listener_=CreateNamedPipeA(name_.c_str(),3|(first?0x80000u:0),9,65,32768,32768,0,&security);
        if (invalid(listener_)) throw std::runtime_error("cannot bind private control pipe");
    }
public:
    explicit Endpoint(const std::string& key):name_(pipe(prefix(key)+std::to_string(pid()))) {
        auto id=user();
        auto sddl="O:"+id+"D:P(A;;GA;;;"+id+")";
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl.c_str(),1,&descriptor_.value,nullptr))
            throw std::runtime_error("cannot restrict local control pipe");
        listen(true);
    }
    ~Endpoint() { if (!invalid(listener_)) CloseHandle(listener_); }
    Stream accept_one() {
        auto connected=ConnectNamedPipe(listener_,nullptr);
        DWORD why=connected?0:GetLastError();
        if (why==536) return {}; // ERROR_PIPE_LISTENING
        Stream next(listener_);
        listen(false);
        if (!connected && why!=535) return {}; // includes clients closed before accept
        return next;
    }
    static Paths find(const std::string& key) {
        Paths paths;
        auto start=prefix(key);
        WIN32_FIND_DATAA info{};
        auto search=FindFirstFileA(pipe(start+"*").c_str(),&info);
        if (invalid(search)) return paths;
        do {
            auto no=endpoint_pid(info.cFileName,start);
            if (no) paths.emplace(pipe(info.cFileName),no);
        } while (FindNextFileA(search,&info));
        FindClose(search);
        return paths;
    }
    static Stream open(const std::string& path,unsigned number) {
        // Identification only. Check the pipe owner and the actual server
        // PID before sending any project path, method or argument.
        Stream s(CreateFileA(path.c_str(),0xc0000000u,0,nullptr,3,0x110000,nullptr));
        if (!s) {
            auto why=GetLastError();
            if (why==2 || why==231) return {};
            throw std::runtime_error("control pipe unavailable or access denied");
        }
        DWORD id=0,nowait=1;
        void* owner=nullptr;
        Local descriptor;
        if (!GetNamedPipeServerProcessId(s.native(),&id) || id!=number ||
            GetSecurityInfo(s.native(),SE_KERNEL_OBJECT,1,&owner,nullptr,nullptr,nullptr,&descriptor.value) ||
            sid(owner)!=user()) throw std::runtime_error("control pipe owner or PID mismatch");
        if (!SetNamedPipeHandleState(s.native(),&nowait,nullptr,nullptr))
            throw std::runtime_error("cannot enable nonblocking control pipe");
        return s;
    }
};
}
