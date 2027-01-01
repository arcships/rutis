#pragma once
// Private stdout channel for SDK manifest probes. Never send the host's
// control input, bearer variables or unrelated inheritable descriptors.
#include <stdexcept>
#include <cstdint>
#include <vector>

#if defined(__ftl_windows__)
extern "C" {
void* probe_stderr(unsigned) __attribute__((import_module("kernel32.dll"),import_name("GetStdHandle")));
unsigned probe_kind(void*) __attribute__((import_module("kernel32.dll"),import_name("GetFileType")));
int probe_dup(void*,void*,void*,void**,unsigned,int,unsigned) __attribute__((import_module("kernel32.dll"),import_name("DuplicateHandle")));
int probe_pipe(void**,void**,void*,unsigned) __attribute__((import_module("kernel32.dll"),import_name("CreatePipe")));
int probe_inherit(void*,unsigned,unsigned) __attribute__((import_module("kernel32.dll"),import_name("SetHandleInformation")));
int probe_ready(void*,void*,unsigned,unsigned*,unsigned*,unsigned*) __attribute__((import_module("kernel32.dll"),import_name("PeekNamedPipe")));
int probe_read(void*,void*,unsigned,unsigned*,void*) __attribute__((import_module("kernel32.dll"),import_name("ReadFile")));
int probe_exit(void*,unsigned*) __attribute__((import_module("kernel32.dll"),import_name("GetExitCodeProcess")));
int probe_attributes(void*,unsigned,unsigned,size_t*) __attribute__((import_module("kernel32.dll"),import_name("InitializeProcThreadAttributeList")));
int probe_attribute(void*,unsigned,size_t,void*,size_t,void*,void*) __attribute__((import_module("kernel32.dll"),import_name("UpdateProcThreadAttribute")));
void probe_clear(void*) __attribute__((import_module("kernel32.dll"),import_name("DeleteProcThreadAttributeList")));
}
#endif
namespace rutis::detail {
struct Capture {
    Capture(const Capture&)=delete;
    Capture& operator=(const Capture&)=delete;
#if defined(_WIN32) || defined(__ftl_windows__)
    void* reader=nullptr;
    void* writer=nullptr;
    void* input=nullptr;
    void* inherited[2]={};
    std::vector<uint64_t> scratch;
#ifdef __ftl_windows__
    using Count=unsigned;
    using List=void*;
    // STARTUPINFOEXW, 64-bit Windows. Standard handles begin at offset 80.
    struct Startup {
        unsigned size=112;
        char first[56]={};
        unsigned flags=0x100;
        char rest[16]={};
        void* input=nullptr;
        void* output=nullptr;
        void* error=nullptr;
        List list=nullptr;
    } startup;
    static_assert(sizeof(Startup)==112);
    static constexpr auto close_handle=__k32_CloseHandle;
#else
    using Count=DWORD;
    using List=LPPROC_THREAD_ATTRIBUTE_LIST;
    STARTUPINFOEXW startup{};
    static constexpr auto close_handle=CloseHandle;
#endif
    List list=nullptr;
    // A detached child cannot use its parent's console handle. When the
    // parent logs to a file or pipe, pass only a duplicate of that handle.
    // With a real console, use a private pipe drained by the parent.
    bool duplicate_log() {
#ifdef __ftl_windows__
        auto log=probe_stderr(unsigned(-12));
        auto kind=probe_kind(log);
        auto process=reinterpret_cast<void*>(intptr_t(-1));
        return (kind==1 || kind==3) && probe_dup(process,log,process,&writer,0,1,2);
#else
        auto log=GetStdHandle(STD_ERROR_HANDLE);
        auto kind=GetFileType(log);
        auto process=GetCurrentProcess();
        return (kind==FILE_TYPE_DISK || kind==FILE_TYPE_PIPE) &&
            DuplicateHandle(process,log,process,&writer,0,TRUE,DUPLICATE_SAME_ACCESS);
#endif
    }
    void duplicate_input() {
#ifdef __ftl_windows__
        auto process=reinterpret_cast<void*>(intptr_t(-1));
        auto src=probe_stderr(unsigned(-10));
        if (!src || !probe_dup(process,src,process,&input,0,1,2))
#else
        auto process=GetCurrentProcess();
        auto src=GetStdHandle(STD_INPUT_HANDLE);
        if (!src || !DuplicateHandle(process,src,process,&input,0,TRUE,DUPLICATE_SAME_ACCESS))
#endif
            throw std::runtime_error("debugger needs a terminal or a pipe on standard input");
    }
    explicit Capture(bool log=false,bool terminal=false) {
        try {
            bool direct=log && duplicate_log();
            size_t size=0;
#ifdef __ftl_windows__
            if (!direct && (!probe_pipe(&reader,&writer,nullptr,0) || !probe_inherit(writer,1,1)))
                throw std::runtime_error("cannot create manifest pipe");
            probe_attributes(nullptr,1,0,&size);
#else
            if (!direct && (!CreatePipe(&reader,&writer,nullptr,0) || !SetHandleInformation(writer,HANDLE_FLAG_INHERIT,HANDLE_FLAG_INHERIT)))
                throw std::runtime_error("cannot create manifest pipe");
            InitializeProcThreadAttributeList(nullptr,1,0,&size);
#endif
            if (terminal) duplicate_input();
            inherited[0]=writer;
            inherited[1]=input;
            size_t handles=sizeof(void*)*(terminal?2:1);
            scratch.resize((size+7)/8);
            auto ptr=reinterpret_cast<List>(scratch.data());
#ifdef __ftl_windows__
            if (!probe_attributes(ptr,1,0,&size)) throw std::runtime_error("manifest process attributes unavailable");
            list=ptr;
            if (!probe_attribute(list,0,0x20002,inherited,handles,nullptr,nullptr))
                throw std::runtime_error("cannot restrict manifest handles");
            startup.input=input;
            startup.output=writer;
            if (log) startup.error=writer;
            startup.list=list;
#else
            if (!InitializeProcThreadAttributeList(ptr,1,0,&size)) throw std::runtime_error("manifest process attributes unavailable");
            list=ptr;
            if (!UpdateProcThreadAttribute(list,0,PROC_THREAD_ATTRIBUTE_HANDLE_LIST,inherited,handles,nullptr,nullptr))
                throw std::runtime_error("cannot restrict manifest handles");
            startup.StartupInfo.cb=sizeof(startup);
            startup.StartupInfo.dwFlags=STARTF_USESTDHANDLES;
            startup.StartupInfo.hStdInput=input;
            startup.StartupInfo.hStdOutput=writer;
            if (log) startup.StartupInfo.hStdError=writer;
            startup.lpAttributeList=list;
#endif
        } catch (...) {close_all();throw;}
    }
    void sent() {
        if (writer) close_handle(writer);
        writer=nullptr;
        if (input) close_handle(input);
        input=nullptr;
    }
    void close_all() {
        sent();
        if (reader) close_handle(reader);
#ifdef __ftl_windows__
        if (list) probe_clear(list);
#else
        if (list) DeleteProcThreadAttributeList(list);
#endif
    }
    ~Capture() {close_all();}
    int read_some(char* dest,int size) {
        Count available=0,got=0;
#ifdef __ftl_windows__
        if (!probe_ready(reader,nullptr,0,nullptr,&available,nullptr)) {
            if (__k32_GetLastError()==109) return -1;
            throw std::runtime_error("manifest pipe unavailable");
        }
        if (available && !probe_read(reader,dest,std::min(available,Count(size)),&got,nullptr))
#else
        if (!PeekNamedPipe(reader,nullptr,0,nullptr,&available,nullptr)) {
            if (GetLastError()==ERROR_BROKEN_PIPE) return -1;
            throw std::runtime_error("manifest pipe unavailable");
        }
        if (available && !ReadFile(reader,dest,std::min(available,Count(size)),&got,nullptr))
#endif
            throw std::runtime_error("cannot read manifest");
        return int(got);
    }
#else
    int reader=-1,writer=-1;
    Capture() {
        int ends[2];
        if (pipe(ends)<0) throw std::runtime_error("cannot create manifest pipe");
        reader=ends[0]; writer=ends[1];
        if (fcntl(reader,F_SETFD,FD_CLOEXEC)<0 || fcntl(writer,F_SETFD,FD_CLOEXEC)<0 ||
            fcntl(reader,F_SETFL,O_NONBLOCK)<0) {
            close(reader);close(writer);
            throw std::runtime_error("cannot configure manifest pipe");
        }
    }
    void sent() {if (writer>=0) close(writer);writer=-1;}
    ~Capture() {sent();close(reader);}
    int read_some(char* dest,int size) {
        auto n=read(reader,dest,size);
        if (n<0 && (errno==EAGAIN || errno==EWOULDBLOCK || errno==EINTR)) return 0;
        if (n<0) throw std::runtime_error("cannot read manifest");
        return n==0 ? -1 : int(n);
    }
#endif
};
} // namespace rutis::detail
