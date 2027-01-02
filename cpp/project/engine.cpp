#include "unity.cpp"
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <filesystem>
#include <stdexcept>

// The linker supplies a distinct writable allocation for this project.
extern "C" volatile unsigned long* volatile rutis_project_table=nullptr;

namespace RutisProject {
namespace fs=std::filesystem;
namespace J=Ftl::Backend::Project;
using Clock=std::chrono::steady_clock;
using namespace Ftl;
long refresh_us=0,read_us=0,open_us=0;
void reset() {
    project_fragment=false;
    project_storage=nullptr;
    project_parser=nullptr;
    project_macros.clear();
    release_ast();
    IR::body_free_lists={};
    IR::project_ir.clear_session();
    Types::open_arrays().clear();
    Types::vector_made().clear();
    Types::void_type=nullptr;
    diag_ctx={}; recover_jmp=nullptr; soft_jmp=nullptr; soft_depth=0;
    diag_state()=DiagState{};
    for(int i=0;i<warn_count;++i) diag_state().enabled[i]=warn_groups[i]&WDefault;
    parse_setup=ParseSetup{};
    lex_options=LexOptions{};
    set_line_map(nullptr);
    arena().clear_session();
}
void run() {
    struct Pass { Pass(){reset();} ~Pass(){reset();} } pass;
    J::begin();
    project_regions=project_ast=project_released=0;
    project_parsed=project_lowered=0;
    project_exceptions.clear();
    set_jobs(1);
    auto& files=ProjectFiles::units;
    Vec<String> args={"ftlc","-std=c++23","-O0","-static","-DRUTIS_PROJECT","-Icpp/include"};
    for (auto& path:files) args.push_back(path);
    Vec<char*> raw;
    for (auto& arg:args) raw.push_back(arg.data());
    raw.push_back(nullptr);
    Options options=parse_args(int(args.size()),raw.data());
    options.time_phases=!!std::getenv("RUTIS_FTLC_TIMING");
    Vec<Unit> units;
    Vec<String> dirs;
    for (auto& d:options.include_dirs) dirs.push_back(canonical_path(d));
    for (usize i=0;i<options.inputs.size();++i) {
        units.push_back(unit_from_source(options,options.inputs[i],&dirs,i));
        units.back().fresh=true;
    }
    if (compile(options,&units,nullptr)) throw std::runtime_error("compile-error");
}
// Optional human-readable query, e.g. RUTIS_FTLC_INDEX=Value::size.
// Report distinct project callees. Site totals count duplicate call sites.
void index_report() {
    const char* filter=std::getenv("RUTIS_FTLC_INDEX");
    if (!filter || !*filter) return;
    Vec<String> rows;
    for (const auto& [id,node]:J::live) {
        if (StringView(filter)!="*" && !node.name.contains(filter) && !node.file.contains(filter)) continue;
        String row=node.file+":"+std::to_string(ProjectFiles::display_line(node.file,node.line))+(node.native?" bound ":" rebuild ")+node.name;
        Vec<String> names;
        for (const auto& target:node.callees) {
            const auto& dep=J::live.at(target);
            names.push_back(dep.name+"@"+dep.file+":"+std::to_string(ProjectFiles::display_line(dep.file,dep.line)));
        }
        std::sort(names.begin(),names.end());
        String last;
        for (auto& name:names) {
            if (last!=name) row+="\n  -> "+name;
            last=name;
        }
        rows.push_back(std::move(row));
    }
    std::sort(rows.begin(),rows.end());
    for (auto& row:rows) std::fprintf(stderr,"%s\n",row.c_str());
}

#define WIN_IMPORT(api) extern "C" __attribute__((import_module("kernel32.dll"),import_name(#api)))
WIN_IMPORT(CreateEventW) void* new_event(void*,int,int,const unsigned short*);
WIN_IMPORT(ReadDirectoryChangesW) int watch_files(void*,void*,unsigned,int,unsigned,unsigned*,void*,void*);
WIN_IMPORT(GetOverlappedResult) int read_done(void*,void*,unsigned*,int);
WIN_IMPORT(CancelIoEx) int cancel_read(void*,void*);
WIN_IMPORT(WaitForSingleObject) unsigned wait_change(void*,unsigned);
WIN_IMPORT(WaitForMultipleObjects) unsigned wait_sources(unsigned,void* const*,int,unsigned);
WIN_IMPORT(CreateWaitableTimerExW) void* new_timer(void*,const unsigned short*,unsigned,unsigned);
WIN_IMPORT(SetWaitableTimer) int set_timer(void*,const i64*,int,void*,void*,int);
WIN_IMPORT(GetCurrentThreadId) unsigned owner_id();
WIN_IMPORT(CreateFileW) void* open_shared(const unsigned short*,unsigned,unsigned,void*,unsigned,unsigned,void*);
WIN_IMPORT(GetFileSizeEx) int shared_size(void*,i64*);
WIN_IMPORT(ReadFile) int read_shared(void*,void*,unsigned,unsigned*,void*);
WIN_IMPORT(CloseHandle) int close_shared(void*);
#include "buffers.inc"
#include "session.inc"
int report(Clock::time_point start,bool first,const String& error,const String& reason) {
    if (error.empty() && std::getenv("RUTIS_FTLC_INDEX")) index_report();
    if (std::getenv("RUTIS_FTLC_VERIFY")) {
        // Re-read every previously exported address after the old RX pages
        // have been unmapped, including after a failed transaction.
        for (const auto& [key,page]:J::pins)
            if (std::memcmp(key.c_str(),page->memory,key.size()+1)) std::abort();
    }
    auto elapsed=std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
    char receipt[128]={};
    if (editing) std::snprintf(receipt,sizeof(receipt)," buffered=1 revision=%zu sync_us=%ld durable=%d written=%zu",
        editing->doc.version,editing->elapsed,int(editing->doc.durable),error.empty()?editing->doc.written:usize(0));
    auto* output=editing ? stdout : stderr;
    std::fprintf(output,"project %s%s ir=%zu functions=%zu bound=%zu calls=%zu generated=%zu switched=%zu callers=%zu jit_bytes=%zu images=%zu retired=%zu literal_bytes=%zu freed_literals=%zu pins=%zu pinned_bytes=%zu release_errors=%zu refresh_us=%ld read_us=%ld open_us=%ld us=%ld mode=%s parsed=%zu lowered=%zu regions=%zu reclaimed=%zu ast_bytes=%zu shared_bytes=%zu reason=%s %s\n",
        !error.empty()?"rejected":first?"ready":"applied",receipt,J::visits,J::live.size(),J::bound,J::edges,
        J::generated,J::published,J::callers,J::retained,J::active_images,J::retired,J::local_bytes,J::retired_literals,J::pins.size(),J::pinned,J::Page::release_errors,refresh_us,read_us,open_us,long(elapsed),project_fragment?"body":"full",project_parsed,project_lowered,project_regions,project_released,project_ast,arena().storage_bytes(),
        reason.empty()?"none":reason.c_str(),error.empty()?J::description.c_str():error.c_str());
    std::fflush(output);
    return error.empty()?0:1;
}
Vec<unsigned short> native_path(const String& file) {
    Vec<unsigned short> path;
    for (auto c:file) path.push_back(c=='/' ? '\\' : c);
    path.push_back(0);
    return path;
}
String read_bytes(void* handle,const String& file) {
    i64 length=0;
    if (!shared_size(handle,&length)) throw std::runtime_error("cannot read "+file);
    if (length<=0) throw std::runtime_error("empty source "+file);
    if (length>4L<<20) throw std::runtime_error("file too large "+file);
    String bytes(usize(length),'\0');
    for (usize pos=0;pos<bytes.size();) {
        unsigned n=0;
        if (!read_shared(handle,bytes.data()+pos,unsigned(bytes.size()-pos),&n,nullptr) || !n)
            throw std::runtime_error("cannot read "+file);
        pos+=n;
    }
    return bytes;
}
String read_shared_source(const String& file) {
    auto path=native_path(file);
    auto started=Clock::now();
    // Allow atomic replacement but never read a half-written open file.
    auto handle=open_shared(path.data(),0x80000000u,5,nullptr,3,0x08000080,nullptr);
    open_us+=long(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-started).count());
    if (handle==reinterpret_cast<void*>(-1)) throw std::runtime_error("cannot read "+file);
    struct Close {void* handle; ~Close(){close_shared(handle);}} close{handle};
    return read_bytes(handle,file);
}
// Windows x64 OVERLAPPED. One outstanding request, rearmed before reading
// any source. The directory handle queues subsequent changes until rearm.
struct Pending {
    u64 internal=0, high=0;
    u32 offset=0, offset_high=0;
    void* event=nullptr;
};
static_assert(sizeof(Pending)==32);
struct Watch {
    void* handle=nullptr;
    void* directory=nullptr;
    void* timer=nullptr;
    Pending pending;
    bool issued=false, rescan=true;
    unsigned owner=0;
    u32 records[16384];
    Clock::time_point active_until{}, notified{};
    ~Watch(){
        if (issued) {
            unsigned done=0;
            cancel_read(directory,&pending);
            read_done(directory,&pending,&done,1);
        }
        if (directory) close_shared(directory);
        if (handle) close_shared(handle);
        if (timer) close_shared(timer);
    }
    void arm() {
        pending={0,0,0,0,handle};
        if (!watch_files(directory,records,sizeof(records),1,1|2|8|16,nullptr,&pending,nullptr))
            throw std::runtime_error("project watch failed");
        issued=true;
    }
    void start() {
        const unsigned short dir[]={'c','p','p',0};
        auto folder=open_shared(dir,1,7,nullptr,3,0x42000000,nullptr);
        if (!folder || folder==reinterpret_cast<void*>(-1)) throw std::runtime_error("cannot watch cpp/");
        directory=folder;
        handle=new_event(nullptr,1,0,nullptr);
        if (!handle) throw std::runtime_error("cannot create project event");
        timer=new_timer(nullptr,nullptr,2,0x00100002);
        owner=owner_id();
        arm();
    }
    // The kernel may report an overflow with zero bytes. On unknown
    // names, directory moves or overflow, reconcile the complete tree.
    void collect(UnorderedSet<String>& paths) {
        unsigned length=0;
        int ok=read_done(directory,&pending,&length,0);
        issued=false;
        if (!ok || !length || length>sizeof(records)) rescan=true;
        for (usize pos=0;!rescan;) {
            if (pos+12>length) {rescan=true;break;}
            auto* row=records+pos/4;
            unsigned next=row[0], n=row[2];
            if ((n&1) || n>length-pos-12) {rescan=true;break;}
            String path="cpp/";
            auto* chars=reinterpret_cast<const unsigned short*>(row+3);
            for (usize k=0;k<n/2;++k) {
                if (chars[k]>=128) {rescan=true;break;}
                path.push_back(chars[k]=='\\' ? '/' : char(chars[k]));
            }
            if (!ProjectFiles::current.contains(path) || path=="cpp/project/stub.cpp") rescan=true;
            else paths.insert(std::move(path));
            if (!next) break;
            if (next%4 || next<12+n || next>length-pos) {rescan=true;break;}
            pos+=next;
        }
        arm();
    }
    // The directory event interrupts both waits. After recent activity,
    // poll the nonblocking control pipe on a high-resolution one-shot
    // timer without changing system timer resolution or busy-spinning.
    unsigned wait(bool retry=false) {
        if (!retry && control.ready) {
            void* handles[]={handle,control.ready};
            auto result=wait_sources(2,handles,0,5);
            return result==1 ? 258 : result;
        }
        if (!timer || (!retry && Clock::now()>=active_until)) return wait_change(handle,5);
        i64 due=-5000; // 500 us
        if (!set_timer(timer,&due,0,nullptr,nullptr,0)) return wait_change(handle,5);
        void* handles[]={handle,timer};
        auto result=wait_sources(2,handles,0,5);
        return result==1 ? 258 : result;
    }
};
Watch source;
bool snapshot(const UnorderedSet<String>& paths);
// FTLC owns mutable process state and thread-local allocators. Reuse one
// compiler thread, with the application stopped at a dev-loop safe point.
struct Worker {
    std::mutex mu;
    std::condition_variable wake;
    bool pending=false, closing=false;
    int result=0;
    std::unique_lock<std::mutex>* guard=nullptr;
    inline static Worker* active=nullptr;
    Clock::time_point start;
    String reason;
    bool first=false, startup_dirty=false;
    std::thread thread;
    void complete(const String& error) {
        result=report(start,first,error,reason);
        reason.clear();
        pending=false;
        wake.notify_one();
    }
    void wait_request() {
        wake.wait(*guard,[&]{return pending || closing;});
        start=Clock::now();
        first=J::initial;
    }
    static void park(Program& p, IR::Module& mod,const IR::LowerOptions& lo,const Backend::CodegenOptions& co) {
        auto& worker=*active;
        for (auto* f:mod.funcs) {
            IR::release_body(*f);
            f->cross_users.clear();
        }
        IR::project_ir.clear_session();
        IR::project_ir.trim_storage();
        Session session{p,mod,lo,co};
        // Freeze the embedded baseline first. Reconcile the tree before
        // advertising readiness so the first save never pays for the scan.
        if (worker.first) {
            source.notified=Clock::now();
            worker.startup_dirty=snapshot({});
        }
        for (;;) {
            worker.complete("");
            worker.wait_request();
            if (worker.closing) return;
            if (std::getenv("RUTIS_FTLC_FULL")) {
                worker.reason="forced";
                return;
            }
            try {
                session.update();
            } catch (const std::exception& e) {
                // A filesystem veto has already passed semantic checks.
                // Never retry a failed save as a full compilation.
                if (editing && editing->writing) throw;
                // The entire speculative arena is discarded before retrying.
                // The published dispatch cells and graph still refer to the
                // last good version. Do not acknowledge this request yet.
                worker.reason=e.what();
                return;
            }
        }
    }
    static int serve(void* arg) {
        auto& worker=*static_cast<Worker*>(arg);
        std::unique_lock<std::mutex> lock(worker.mu);
        worker.guard=&lock;
        active=&worker;
        project_park=park;
        worker.wait_request();
        while (!worker.closing) {
            try { run(); }
            catch (const std::exception& e) {
                worker.complete(e.what());
                worker.wait_request();
            }
        }
        return 0;
    }
    Worker() : thread([this]{Ftl::run_with_large_stack(128UL<<20,serve,this);}) {}
    ~Worker() {
        {std::lock_guard<std::mutex> lock(mu); closing=true;}
        wake.notify_all();
        thread.join();
    }
    int compile_now() {
        std::unique_lock<std::mutex> lock(mu);
        pending=true;
        wake.notify_one();
        wake.wait(lock,[&]{return !pending;});
        return result;
    }
};
std::unique_ptr<Worker> compiler;
bool snapshot(const UnorderedSet<String>& paths) {
    using namespace ProjectFiles;
    if (source.rescan) {
        for (const auto& file:fs::directory_iterator("cpp/src")) {
            auto path=file.path();
            if (path.extension()==".cpp" && !base.contains("cpp/src/"+path.filename().string()))
                throw std::runtime_error("rebuild-required new source "+path.filename().string());
        }
    }
    open_us=0;
    auto started=Clock::now();
    Files changed;
    auto check_file=[&](const String& file) {
        if (file=="cpp/project/stub.cpp" || documents.contains(file)) return;
        auto bytes=read_shared_source(file);
        if (bytes.starts_with("\xef\xbb\xbf")) bytes.erase(0,3);
        if (bytes.find('\r')!=String::npos)
            bytes.erase(std::remove(bytes.begin(),bytes.end(),'\r'),bytes.end());
        if (current.at(file)!=bytes) changed[file]=std::move(bytes);
    };
    if (source.rescan) {
        for (auto& [file,src]:base) check_file(file);
    } else for (auto& file:paths) check_file(file);
    source.rescan=false;
    if (changed.empty()) return false;
    for (auto& [file,src]:changed) current.at(file)=std::move(src);
    auto end=Clock::now();
    refresh_us=long(std::chrono::duration_cast<std::chrono::microseconds>(end-source.notified).count());
    read_us=long(std::chrono::duration_cast<std::chrono::microseconds>(end-started).count());
    return true;
}
// Invoked only by the original development loop on the owner thread.
void command(StringView line) {
    if (line.size()>file_limit || line.contains('\0') || line.contains('\r'))
        throw std::runtime_error("invalid-line");
    Vec<StringView> parts;
    for (;;) {
        auto end=line.find('\t');
        parts.push_back(line.substr(0,end));
        if (parts.size()>131) throw std::runtime_error("too-many-edits");
        if (end==StringView::npos) break;
        line.remove_prefix(end+1);
    }
    if (parts.size()<2) throw std::runtime_error("invalid-command");
    String key(parts[1]);
    auto& files=ProjectFiles::current;
    if (!key.starts_with("cpp/src/") || !key.ends_with(".cpp") || !files.contains(key))
        throw std::runtime_error("unknown-source");
    auto& text=files.at(key);
    if ((parts[0]=="@open" || parts[0]=="@open-durable") && parts.size()==2) {
        if (!documents.contains(key)) {
            auto doc=std::make_unique<Document>();
            doc->durable=parts[0]=="@open-durable";
            doc->open(key,text);
            control.start();
            doc->version=++next_version;
            documents.emplace(key,std::move(doc));
        }
        auto& doc=*documents.at(key);
        if (doc.durable!=(parts[0]=="@open-durable")) throw std::runtime_error("mode-mismatch");
        if (doc.failed) throw std::runtime_error("disk-recovery-required");
        auto quoted=quote_source(text);
        std::fprintf(stdout,"@source\t%zu\t",doc.version);
        std::fwrite(quoted.data(),1,quoted.size(),stdout);
        std::fputc('\n',stdout);
        return;
    }
    if (!documents.contains(key)) throw std::runtime_error("not-open");
    auto& doc=*documents.at(key);
    if (parts.size()<3 || parts[2]!=std::to_string(doc.version))
        throw std::runtime_error("stale-version");
    if (parts[0]=="@flush" && parts.size()==3) {
        doc.flush();
        std::fprintf(stdout,"@flushed\n");
        return;
    }
    if (parts[0]=="@close" && parts.size()==3) {
        doc.flush();
        documents.erase(key);
        std::fprintf(stdout,"@closed\n");
        return;
    }
    if (doc.failed) throw std::runtime_error("disk-recovery-required");
    if (parts[0]!="@edit" || parts.size()<5 || parts.size()%2==0)
        throw std::runtime_error("invalid-command");
    auto candidate=replace_text(parts,text);
    candidate.swap(text);
    Save tx{doc,candidate,text};
    editing=&tx;
    J::save_source=persist;
    refresh_us=read_us=open_us=0;
    // Synchronous handoff. The compiler never retains references to the
    // stack transaction after compile_now returns.
    auto rejected=compiler->compile_now();
    J::save_source=nullptr;
    editing=nullptr;
    if (rejected) candidate.swap(text);
}
}
extern "C" void rutis_project_start() {
    using namespace RutisProject;
    source.start();
    ProjectFiles::init();
    J::load_catalog(rutis_project_table);
    compiler=std::make_unique<Worker>();
    if (compiler->compile_now()) throw std::runtime_error("project compilation failed");
    if (compiler->startup_dirty) compiler->compile_now();
}
extern "C" void rutis_project_tick() {
    using namespace RutisProject;
    if (owner_id()!=source.owner) throw std::runtime_error("project tick outside owner thread");
    auto result=source.wait();
    // A timeout leaves the pending directory read intact.
    if (result==258) return;
    source.notified=Clock::now();
    UnorderedSet<String> paths;
    for (int attempt=0;;++attempt) {
        if (result!=0 && result!=258) throw std::runtime_error("project watch failed");
        for (int i=0;i<8 && !result;++i) {
            source.collect(paths);
            result=wait_change(source.handle,0);
        }
        try {
            if (snapshot(paths)) compiler->compile_now();
            break;
        } catch (const std::exception& e) {
            StringView what=e.what();
            if (attempt>=6 || !(what.starts_with("cannot read ") || what.starts_with("empty source "))) {
                source.rescan=true;
                std::fprintf(stderr,"project rejected switched=0 %s\n",e.what());
                break;
            }
            result=source.wait(true);
        }
    }
    source.active_until=Clock::now()+std::chrono::milliseconds(24);
}

extern "C" int rutis_project_input(char* bytes,unsigned capacity) {
    return RutisProject::control.take(bytes,capacity);
}
extern "C" bool rutis_project_command(const char* text, size_t size) {
    using namespace RutisProject;
    if (!size || *text!='@') return false;
    if (owner_id()!=source.owner) throw std::runtime_error("project command outside owner thread");
    if (text[size-1]=='\r') --size;
    try { command(StringView(text,size)); }
    catch (const std::exception& e) {std::fprintf(stdout,"@error %s\n",e.what());}
    std::fflush(stdout);
    source.active_until=Clock::now()+std::chrono::milliseconds(24);
    return true;
}
