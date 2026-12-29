// One writer for the explicitly opened documents. The directory watcher
// continues to handle every other file. No file path comes from a command
// unless it is also a canonical key of the embedded source manifest.
WIN_IMPORT(WriteFile) int write_buffer(void*,const void*,unsigned,unsigned*,void*);
WIN_IMPORT(SetFilePointerEx) int seek_buffer(void*,i64,i64*,unsigned);
WIN_IMPORT(SetEndOfFile) int resize_buffer(void*);
WIN_IMPORT(FlushFileBuffers) int flush_buffer(void*);
WIN_IMPORT(GetFileInformationByHandle) int file_info(void*,void*);
WIN_IMPORT(LockFileEx) int lock_range(void*,unsigned,unsigned,unsigned,unsigned,void*);
WIN_IMPORT(UnlockFileEx) int unlock_range(void*,unsigned,unsigned,unsigned,void*);
WIN_IMPORT(GetStdHandle) void* get_input(unsigned);
WIN_IMPORT(GetFileType) unsigned input_type(void*);
WIN_IMPORT(OpenThread) void* open_reader(unsigned,int,unsigned);
WIN_IMPORT(CancelSynchronousIo) int cancel_input(void*);
WIN_IMPORT(SetEvent) int signal_input(void*);
WIN_IMPORT(ResetEvent) int reset_input(void*);
#undef WIN_IMPORT

constexpr usize file_limit=4UL<<20;
String read_bytes(void* handle,const String& file);
Vec<unsigned short> native_path(const String& file);
struct Document {
    void* file=nullptr;
    bool bom=false, crlf=false, failed=false, durable=false, dirty=false;
    usize version=0;
    ~Document(){
        if (!file) return;
        if (dirty && !flush_buffer(file)) std::fprintf(stderr,"project buffer flush failed on exit\n");
        close_shared(file);
    }
    void flush() {
        if (dirty && !flush_buffer(file)) throw std::runtime_error("flush-failed");
        dirty=false;
    }
    void open(const String& name,const String& text) {
        auto path=native_path(name);
        // OPEN_EXISTING. Keep reads available, deny replacement or a
        // second writer until release. Reject links and non-regular files.
        auto h=open_shared(path.data(),0xc0000000u,1,nullptr,3,0x00200080,nullptr);
        if (h==reinterpret_cast<void*>(-1)) throw std::runtime_error("cannot-open");
        file=h;
        unsigned info[13]={};
        if (!file_info(file,info) || (info[0] & (0x400|0x10)) || info[10]!=1)
            throw std::runtime_error("not-regular");
        auto original=read_bytes(file,name);
        bom=original.starts_with("\xef\xbb\xbf");
        crlf=original.contains('\r');
        if (encode(text)!=original) throw std::runtime_error("disk-mismatch");
    }
    String encode(const String& text) const {
        if (!bom && !crlf) return text;
        String bytes=bom ? "\xef\xbb\xbf" : "";
        bytes.reserve(text.size()+128);
        for (char ch:text) {
            if (crlf && ch=='\n') bytes+='\r';
            bytes+=ch;
        }
        return bytes;
    }
    usize written=0;
    bool write(const String& data,usize start,usize end,bool shrink) {
        if (!seek_buffer(file,i64(start),nullptr,0)) return false;
        for (usize at=start;at<end;) {
            unsigned n=0;
            if (!write_buffer(file,data.data()+at,unsigned(end-at),&n,nullptr) || !n) return false;
            at+=n;
        }
        dirty=true;
        if ((shrink && !resize_buffer(file)) || (durable && !flush_buffer(file))) return false;
        dirty=!durable;
        return true;
    }
    void sync(const String& old_text,const String& new_text) {
        const auto& before=(bom || crlf) ? encode(old_text) : old_text;
        const auto& after=(bom || crlf) ? encode(new_text) : new_text;
        if (after.size()>file_limit) throw std::runtime_error("file-too-large");
        // If the size changes the suffix has to move too. Otherwise
        // only touch the span whose bytes differ, even for a long file.
        usize first=0,end=after.size();
        while (first<before.size() && first<end && before[first]==after[first]) ++first;
        if (before.size()==end)
            while (end>first && before[end-1]==after[end-1]) --end;
        // Guard the whole allowed range, including expansion and truncation.
        // All memory allocation precedes the first write.
        u64 offset[4]={};
        if (!lock_range(file,3,0,unsigned(file_limit),0,offset)) throw std::runtime_error("file-busy");
        bool ok=write(after,first,end,after.size()<before.size());
        bool restored=ok || write(before,0,before.size(),true);
        written=ok ? end-first : 0;
        if (!unlock_range(file,0,unsigned(file_limit),0,offset) || !restored) {
            failed=true;
            throw std::runtime_error("disk-recovery-required");
        }
        if (!ok) throw std::runtime_error("disk-write-failed");
    }
};
inline UnorderedMap<String,Unique<Document>> documents;
inline usize next_version=0;
struct Save {
    Document& doc;
    const String& prior;
    const String& candidate;
    bool writing=false;
    long elapsed=0;
};
inline Save* editing=nullptr;
void persist() {
    auto& tx=*editing;
    tx.writing=true;
    auto start=Clock::now();
    tx.doc.sync(tx.prior,tx.candidate);
    tx.elapsed=long(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count());
    tx.doc.version=++next_version;
}
// A single bounded, blocking pipe reader makes stdin a waitable event.
// It never calls project code, owns no compiler state and cannot read
// ahead beyond a single block. File notifications remain independently
// waitable while a command is incomplete.
struct ControlPipe {
    std::mutex mutex;
    std::condition_variable wake;
    void *ready=nullptr, *reader=nullptr;
    bool stopping=false, initialized=false, done=false;
    char data[8192];
    int size=-1;
    std::thread thread;
    ~ControlPipe() {
        if (!ready) return;
        {
            std::unique_lock<std::mutex> guard(mutex);
            stopping=true;
            wake.notify_all();
            // Also handles shutdown with the writer still connected.
            while (!done) {
                if (reader) cancel_input(reader);
                wake.wait_for(guard,std::chrono::milliseconds(5));
            }
        }
        thread.join();
        if (reader) close_shared(reader);
        close_shared(ready);
    }
    void start() {
        if (ready || initialized) return;
        auto h=get_input(unsigned(-10));
        if (input_type(h)!=3) return;
        auto event=new_event(nullptr,1,0,nullptr);
        if (!event) return;
        std::unique_lock<std::mutex> guard(mutex);
        ready=event;
        thread=std::thread([this,h]{
            std::unique_lock<std::mutex> lock(mutex);
            reader=open_reader(1,0,owner_id());
            initialized=true;
            wake.notify_all();
            while (reader && !stopping) {
                lock.unlock();
                unsigned n=0;
                if (!read_shared(h,data,sizeof(data),&n,nullptr)) n=0;
                lock.lock();
                size=int(n);
                signal_input(ready);
                if (!n) break;
                wake.wait(lock,[&]{return size<0 || stopping;});
            }
            done=true;
            wake.notify_all();
        });
        wake.wait(guard,[&]{return initialized;});
        if (!reader) {
            thread.join();
            close_shared(ready);
            ready=nullptr;
        }
    }
    int take(char* bytes,unsigned capacity) {
        if (!ready) return -2;
        std::lock_guard<std::mutex> guard(mutex);
        if (size<=0) return size;
        if (unsigned(size)>capacity) throw std::runtime_error("project input block too small");
        auto count=size;
        std::memcpy(bytes,data,size);
        reset_input(ready);
        size=-1;
        wake.notify_one();
        return count;
    }
};
ControlPipe control;

// A line of tab-separated UTF-8 text with reversible escapes, independent
// of the service request protocol. Replacements apply in order to one file.
String quote_source(StringView text) {
    String out;
    out.reserve(text.size());
    for (char c:text) {
        if (c=='\\') out+="\\\\";
        else if (c=='\n') out+="\\n";
        else if (c=='\t') out+="\\t";
        else out+=c;
    }
    return out;
}
String unquote_source(StringView text) {
    String out;
    out.reserve(text.size());
    for (usize i=0;i<text.size();++i) {
        if (text[i]!='\\') {out+=text[i];continue;}
        if (++i>=text.size()) throw std::runtime_error("invalid-escape");
        if (text[i]=='n') out+='\n';
        else if (text[i]=='t') out+='\t';
        else if (text[i]=='\\') out+='\\';
        else throw std::runtime_error("invalid-escape");
    }
    return out;
}
String replace_text(const Vec<StringView>& parts,const String& initial) {
    String result=initial;
    for (usize k=3;k<parts.size();k+=2) {
        auto old=unquote_source(parts[k]);
        auto next=unquote_source(parts[k+1]);
        auto where=result.find(old);
        if (old.empty() || where==String::npos) throw std::runtime_error("missing-context");
        if (result.find(old,where+1)!=String::npos) throw std::runtime_error("ambiguous-context");
        if (result.size()-old.size()+next.size()>file_limit) throw std::runtime_error("file-too-large");
        result.replace(where,old.size(),next);
    }
    if (result.empty() || result==initial) throw std::runtime_error("empty-edit");
    return result;
}
