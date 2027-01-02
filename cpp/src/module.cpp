#include <rutis/runtime.hpp>
#include "module_engine.hpp"
#include "transition.hpp"
#include "module_handles.hpp"
#include "contracts.hpp"
#include <algorithm>
#include <vector>
#include <atomic>
#include "paths.hpp"
#include <deque>
#include <cmath>
#include <iostream>
#include <fstream>
#include <sstream>

namespace rutis {
namespace {
using namespace detail;
using Word=Module::Word;
#include "module_graph.inc"
struct Definition {
    GraphSchema graph;
    Names inject, optional, events;
    struct Timer {std::string name; Word ms; bool repeat;};
    std::vector<Timer> timers;
    Json exports=Json::object(), config;
    unsigned version=1;
};

// Host storage is stable for the duration of one call. Plugin errors are
// recorded here so an exception never has to unwind through JIT code.
#ifdef RUTIS_CPP_ENGINE
extern "C" __attribute__((import_module("kernel32.dll"),import_name("GetModuleHandleA"))) void* module_handle(const char*);
extern "C" __attribute__((import_module("kernel32.dll"),import_name("GetProcAddress"))) void* module_address(void*,const char*);
#endif
// Allocate once per 256 values. Interleaved calls get disjoint page numbers.
// Never recycle a page, even on a rejected reload or failed callback.
using Page=unsigned long long;
std::atomic<Page> next_page{1};
Page reserve_page() {
    auto p=next_page.load();
    for (;;) {
        if (p>handles::last_page()) throw std::runtime_error("module value space exhausted");
        if (next_page.compare_exchange_weak(p,p+1)) return p;
    }
}
struct Frame {
    Module api;
    Definition* definition=nullptr;
    const Context* ctx=nullptr;
    const Json *config=nullptr,*args=nullptr;
    const EventNext* next=nullptr;
    Json result,saved;
    bool dirty=false;
    std::vector<Page> pages;
    std::deque<Json> values;
    std::deque<std::string> strings;
    std::string error;

    explicit Frame(Module::Phase phase,const char* name="",const char* op="")
#ifdef RUTIS_CPP_ENGINE
        :api{this,module_address(module_handle(nullptr),"rutis_module_dispatch"),phase,name,op} {
        if (!api.dispatch) throw std::runtime_error("module bridge unavailable");
    }
#else
        :api{this,dispatch,phase,name,op} {}
#endif
    Word add(Json v) {
        const auto offset=handles::slot(values.size());
        if (!offset) pages.push_back(reserve_page());
        values.push_back(std::move(v));
        return Word(handles::pack(pages.back(),offset));
    }
    Json& value(Word id) {
        if (id>0) {
            auto page=handles::page(Page(id));
            auto it=std::lower_bound(pages.begin(),pages.end(),page);
            if (it!=pages.end() && *it==page) {
                auto pos=handles::index(Page(id),Page(it-pages.begin()));
                if (pos<values.size()) return values[size_t(pos)];
            }
        }
        throw std::runtime_error("invalid or stale module value");
    }
    Json& checked(Word id,unsigned expected,const char* message) {
        auto& v=value(id);
        if (!rutis_checked::accepts(expected,module_kind(v))) throw std::runtime_error(message);
        return v;
    }
    Word text(std::string data) {
        strings.push_back(std::move(data));
        return reinterpret_cast<Word>(strings.back().c_str());
    }
    static Word dispatch(void* self,int op,const char* a,const char* b,Word x,Word y) {
        auto& f=*static_cast<Frame*>(self);
        if (op==Module::Failed) return !f.error.empty();
        if (op==Module::Api) return RUTIS_MODULE_API;
        try {
            if (f.error.empty()) return f.request(op,a,b,x,y);
        } catch (const std::exception& e) {f.error=e.what();}
        catch (...) {f.error="module callback failed";}
        if (op==Module::Text || op==Module::Dump || op==Module::Kind ||
            op==Module::Key || op==Module::Identity) return reinterpret_cast<Word>("");
        return 0;
    }
    Word request(int op,const char* a,const char* b,Word x,Word y) {
        using M=Module;
        if (op==M::Error) throw std::runtime_error(a && *a ? a : "module failed");
        if (definition) {
            auto& d=*definition;
            switch (op) {
            case M::GraphField:
                d.graph.declare(a,b,reinterpret_cast<const char*>(x),reinterpret_cast<const char*>(y));break;
            case M::GraphRename:d.graph.rename(a,b,reinterpret_cast<const char*>(x));break;
            case M::Require:d.inject.insert(a);break;
            case M::Optional:d.optional.insert(a);break;
            case M::Provide:{
                auto& methods=d.exports[a];
                if (methods.is_null()) methods=Json::object();
                if (methods.contains(b)) throw std::runtime_error("duplicate module method");
                methods[b]=x?"async":"sync";
                break;
            }
            case M::Schema:d.config=Json::parse(a);break;
            case M::Subscribe:d.events.insert(a);break;
            case M::Schedule:
                if (!a || !*a || x<=0 || x>2147483647) throw std::runtime_error("invalid module timer");
                d.timers.push_back({a,x,y!=0});break;
            case M::Version:
                if (x<=0 || x>2147483647) throw std::runtime_error("invalid state version");
                d.version=unsigned(x);break;
            default:throw std::runtime_error("operation unavailable during declaration");
            }
            return 0;
        }
        switch (op) {
        case M::GraphNode:{
            if (!a || !*a || !b || !*b || !value(y).is_object())
                throw std::runtime_error("invalid graph node");
            auto& table=value(x).at("nodes");
            if (table.contains(a) && table.at(a).at("type")!=b)
                throw std::runtime_error("graph node changed class");
            table[a]=Json{{"type",b},{"fields",value(y)}};
            return 0;
        }
        case M::Identity:return text(ctx->id());
        case M::Configuration:return add(*config);
        case M::Cancelled:return ctx->cancelled();
        case M::Previous:return ctx->previous_version();
        case M::State:return add(saved);
        case M::Save:saved=value(x);dirty=true;return 0;
        case M::Argument:
            if (x<0 || size_t(x)>=args->size()) throw std::runtime_error("missing argument "+std::to_string(x));
            return add(args->at(size_t(x)));
        case M::Count:return Word(args->size());
        case M::Kind:return text(value(x).type_name());
        case M::Contains:return value(x).contains(a);
        case M::Key:{
            auto& fields=value(x).items();
            if (y<0 || size_t(y)>=fields.size()) throw std::runtime_error("invalid key index");
            auto it=fields.begin();
            while (y-->0) ++it;
            return text(it->first);
        }
        case M::Null:return add(nullptr);
        case M::Boolean:return add(bool(x));
        case M::Truth:return checked(x,2,"expected boolean").get<bool>();
        case M::Real:{
            auto n=*reinterpret_cast<const double*>(x);
            if (!std::isfinite(n)) throw std::runtime_error("expected finite number");
            return add(n);
        }
        case M::Decimal:*reinterpret_cast<double*>(y)=checked(x,4,"expected number").get<double>();return 0;
        case M::Methods:return add(ctx->methods(a));
        case M::Log:std::cerr<<"["<<ctx->id()<<"] "<<a<<'\n';return 0;
        case M::Next:
            if (!next || !*next) throw std::runtime_error("next requires a waterfall listener");
            return add((*next)());
        case M::Number:return std::stoll(checked(x,3,"expected integer").dump());
        case M::Text:return text(checked(x,5,"expected string").text());
        case M::Integer:return add(x);
        case M::String:return add(a);
        case M::List:return add(Json::array());
        case M::Object:return add(Json::object());
        case M::Append:value(x).push_back(value(y));return 0;
        case M::Put:value(x)[a]=value(y);return 0;
        case M::Lookup:return add(checked(x,7,"expected object").at(a));
        case M::At:return add(checked(x,6,"expected array").at(size_t(y)));
        case M::Request:return add(ctx->call(a,b,value(x)));
        case M::Has:return ctx->has(a);
        case M::Emit:return add(ctx->dispatch(a,b,value(x)));
        case M::Reply:result=value(x);return 0;
        case M::Parse:return add(Json::parse(a));
        case M::Dump:return text(value(x).dump());
        case M::Present:return !value(x).is_null();
        case M::Size:return Word(value(x).size());
        default:throw std::runtime_error("operation requires declaration");
        }
    }
};
struct Loaded {
    Image entry;
    Definition decl;
    explicit Loaded(Image img,const std::string& name):entry(std::move(img)) {
        Frame f(Module::Describe,name.c_str());
        f.definition=&decl;
        entry(f.api);
        if (!f.error.empty()) throw std::runtime_error(f.error);
        decl.graph.check();
    }
    Json run(Context ctx,const Json& config,Module::Phase phase,const std::string& name="",
             const std::string& op="",const Json& args=Json::array(),const EventNext* next=nullptr) const {
        Frame f(phase,name.c_str(),op.c_str());
        f.ctx=&ctx;
        f.config=&config;
        f.args=&args;
        f.next=next;
        if (phase!=Module::Stop) f.saved=ctx.snapshot();
        bool graph=!decl.graph.types.empty();
        if (phase==Module::Start && ctx.previous_version()) {
            if (graph) {
                f.saved=decl.graph.migrate(f.saved,true);
                f.dirty=true;
            } else if (f.saved.is_object() && f.saved.contains("$rutis_graph") &&
                       f.saved.contains("nodes") && f.saved.contains("root"))
                throw std::runtime_error("missing graph declaration");
        }
        entry(f.api);
        if (!f.error.empty()) throw std::runtime_error(f.error);
        if (phase!=Module::Stop) {
            if (graph && (f.dirty || phase==Module::Start)) f.saved=decl.graph.migrate(f.saved,false);
            if (f.dirty) ctx.save(std::move(f.saved));
        }
        return f.result;
    }
};
NativeModule load(Image image,const std::string& backend,const std::string& name={}) {
    auto lib=std::make_shared<Loaded>(std::move(image),name);
    auto& d=lib->decl;
    Json schema={{"provides",d.exports},{"config",d.config},{"inject",d.inject},{"optional",d.optional}};
    return {schema,[lib](Context ctx,const Json& config) {
        ctx.effect([lib,ctx,config]{lib->run(ctx,config,Module::Stop);});
        lib->run(ctx,config,Module::Start);
        for (auto& timer : lib->decl.timers) {
            auto tick=[lib,ctx,config,name=timer.name]{lib->run(ctx,config,Module::Timer,name);};
            auto delay=std::chrono::milliseconds(timer.ms);
            if (timer.repeat) ctx.interval(delay,tick);
            else ctx.timeout(delay,tick);
        }
        for (auto& name : lib->decl.events) ctx.on_route(name,[lib,ctx,config,name](const Json& args,const EventNext& next){
            return lib->run(ctx,config,Module::Event,name,"",args,&next);
        });
        for (auto& [name,shape] : lib->decl.exports.items()) {
            ctx.provide(name,{shape,[lib,ctx,config,name](const std::string& method,const Json& args){
                return lib->run(ctx,config,Module::Invoke,name,method,args);
            }});
        }
    },d.version,backend};
}

std::string read_text(const fs::path& p) {
    std::ifstream in(p,std::ios::binary);
    if (!in) throw std::runtime_error("cannot read C++ source: "+utf8(p));
    return std::string(std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>());
}
#ifndef RUTIS_NO_SOURCE_MODULES
struct Sources {
    fs::path root;
    std::vector<fs::path> files;
    std::set<fs::path> visiting;
    std::string expand(fs::path p) {
        p=fs::canonical(p);
        auto rel=p.lexically_relative(root);
        if (rel.empty() || *rel.begin()==".." || !visiting.insert(p).second || visiting.size()>64)
            throw std::runtime_error("invalid C++ include: "+utf8(p));
        files.push_back(p);
        std::istringstream lines(read_text(p));
        auto location=[&](unsigned n) {
            return "#line "+std::to_string(n)+" "+Json(rel.generic_string()).dump()+"\n";
        };
        unsigned number=0;
        std::string line,src=location(1);
        while (std::getline(lines,line)) {
            ++number;
            auto i=line.find_first_not_of(" \t");
            if (i!=line.npos && line.compare(i,8,"#include")==0) {
                auto a=line.find_first_not_of(" \t",i+8);
                if (a!=line.npos && line[a]=='"') {
                    auto b=line.find('"',a+1);
                    if (b==line.npos) throw std::runtime_error("bad C++ include: "+line);
                    src+=expand(p.parent_path()/path_of(line.substr(a+1,b-a-1)))+location(number+1);
                    continue;
                }
                if (a!=line.npos && line.substr(a).starts_with("<pkg/")) {
                    auto b=line.find('>',a+1);
                    auto header=line.substr(a+1,b-a-1);
                    if (b==line.npos || header.find("..")!=header.npos ||
                        header.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-./")!=header.npos)
                        throw std::runtime_error("invalid package include: "+line);
                    auto child=root/".rutis/include"/path_of(header);
                    if (!fs::is_regular_file(child)) throw std::runtime_error("missing "+header+", run install");
                    src+=expand(child)+location(number+1);
                    continue;
                }
                if (a!=line.npos && line.substr(a).starts_with("<rutis/module.hpp>")) {src+="\n";continue;}
            }
            src+=line+"\n";
        }
        visiting.erase(p);
        return src;
    }
};
#endif
}
#ifdef RUTIS_CPP_ENGINE
extern "C" __attribute__((export_name("rutis_module_dispatch")))
long long rutis_module_dispatch(void* self,int op,const char* a,const char* b,long long x,long long y) {
    return Frame::dispatch(self,op,a,b,x,y);
}
#endif
#ifndef RUTIS_NO_RUST_NATIVE
NativeModule load_rust_module(const std::filesystem::path& binary,const std::string& name) {
    return load(detail::rust_image(binary),"rust-native",name);
}
#endif
#ifndef RUTIS_NO_SOURCE_MODULES
RuntimePlan cpp_module(const std::string& name,const Json& settings,const std::filesystem::path& base) {
    using namespace detail;
    if (name.empty() || name.starts_with("/") || name.find("..")!=name.npos ||
        name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-./")!=name.npos)
        throw std::runtime_error("invalid C++ module: "+name);
    auto root=resolve_path(base,path_of(settings.value("project",".")));
    auto file=root/path_of(name);
    if (settings.value("packages",false) && name.find('/')==name.npos) {
        auto installed=root/".rutis/packages"/path_of(name)/"plugin.cpp";
        if (fs::is_regular_file(installed)) {
            if (fs::exists(file) || fs::exists(root/path_of(name+".cpp")))
                throw std::runtime_error("ambiguous C++ module: "+name);
            file=installed;
        }
    }
    if (fs::is_directory(file)) file/="plugin.cpp";
    else if (file.extension()!=".cpp") file+=".cpp";
    if (!fs::is_regular_file(file)) throw std::runtime_error("missing C++ module: "+name);
    Sources sources{fs::canonical(root),{},{}};
    auto src=sources.expand(file);
    auto path=utf8(sources.files.front());
    RuntimePlan plan{path,{},std::move(sources.files)};
    plan.instantiate=[src=std::move(src),path]{
        try {return load(compile_module(src,path),module_backend());}
        catch (const std::exception& e) {throw std::runtime_error(path+": "+e.what());}
    };
    return plan;
}
#endif
} // namespace rutis
