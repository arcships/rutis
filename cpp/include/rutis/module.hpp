#ifndef RUTIS_MODULE_HPP
#define RUTIS_MODULE_HPP
#define RUTIS_MODULE_API 1
// A call borrows this frame. Values returned by the API are valid only until
// the entry returns. Neither allocator ownership nor exceptions cross images.
namespace rutis {
#ifdef RUTIS_CPP_ENGINE
extern "C" long long rutis_module_dispatch(void*,int,const char*,const char*,long long,long long);
#endif
#ifdef RUTIS_IMAGE
extern "C" __attribute__((import_module("*"),import_name("rutis_module_dispatch")))
long long module_callback(void*,void*,int,const char*,const char*,long long,long long);
#endif
struct Module {
    using Word = long long;
    struct Value { Word slot; };
    enum Phase : int { Describe, Start, Invoke, Event, Stop, Timer };
    enum Op {
        Require, Optional, Provide, Schema, Subscribe, Configuration, State,
        Save, Previous, Version, Argument, Number, Text, Integer, String,
        List, Append, Lookup, At, Request, Emit, Reply, Error, Cancelled,
        Parse, Dump, Size, Present, Has, Object, Put, Schedule, Identity,
        Api, Count, Contains, Kind, Null, Boolean, Truth, Real, Decimal,
        Methods, Next, Failed, Log, Key, GraphField, GraphRename, GraphNode
    };
    void* owner;
#if defined(RUTIS_IMAGE) || defined(RUTIS_CPP_ENGINE)
    void* dispatch;
#else
    Word (*dispatch)(void*,int,const char*,const char*,Word,Word);
#endif
    Phase phase;
    const char* target;
    const char* operation;

    Word send(int op,const char* a=nullptr,const char* b=nullptr,Word x=0,Word y=0) const {
#ifdef RUTIS_IMAGE
        return module_callback(dispatch,owner,op,a,b,x,y);
#elif defined(RUTIS_CPP_ENGINE)
        return rutis_module_dispatch(owner,op,a,b,x,y);
#else
        return dispatch(owner,op,a,b,x,y);
#endif
    }
    static bool equal(const char* a,const char* b) {
        while (*a && *a==*b) {++a;++b;}
        return *a==*b;
    }
    bool defining() const {return phase==Describe;}
    bool starting() const {return phase==Start;}
    bool stopping() const {return phase==Stop;}
    bool method(const char* name) const {return phase==Invoke && equal(name,operation);}
    bool service(const char* name) const {return phase==Invoke && equal(name,target);}
    bool event(const char* name) const {return phase==Event && equal(name,target);}
    bool timer(const char* name) const {return phase==Timer && equal(name,target);}
    // Each branch declares its own route on the discovery pass. Keep
    // these branches reachable during discovery as well as invocation.
    bool handle(const char* name,const char* op,bool async=false) const {
        if (defining()) provide(name,op,async);
        return service(name) && method(op);
    }
    bool listen(const char* name) const {
        if (defining()) on(name);
        return event(name);
    }
    Word api() const {return send(Api);}
    bool failed() const {return send(Failed)!=0;}
    void log(const char* message) const {send(Log,message);}
    const char* id() const {return reinterpret_cast<const char*>(send(Identity));}
    bool cancelled() const {return send(Cancelled)!=0;}

    void require(const char* name) const {send(Require,name);}
    void optional(const char* name) const {send(Optional,name);}
    void provide(const char* name,const char* method,bool async=false) const {
        send(Provide,name,method,async);
    }
    void schema(const char* json) const {send(Schema,json);}
    void on(const char* name) const {send(Subscribe,name);}
    void timeout(const char* name,Word ms) const {send(Schedule,name,nullptr,ms,0);}
    void interval(const char* name,Word ms) const {send(Schedule,name,nullptr,ms,1);}
    void version(Word n) const {send(Version,nullptr,nullptr,n);}
    Word previous_version() const {return send(Previous);}
    bool has(const char* name) const {return send(Has,name)!=0;}
    Value config() const {return {send(Configuration)};}
    Value state() const {return {send(State)};}
    void save(Value value) const {send(Save,nullptr,nullptr,value.slot);}
    Value methods(const char* service) const {return {send(Methods,service)};}
    Word argc() const {return send(Count);}
    bool arity(Word min, Word max) const {
        if (argc()>=min && argc()<=max) return true;
        fail("wrong number of arguments");
        return false;
    }
    Value arg(Word n) const {return {send(Argument,nullptr,nullptr,n)};}
    Value arg_or(Word n,Value fallback) const {
        if (n<0 || n>=argc()) return fallback;
        return arg(n);
    }
    Value null() const {return {send(Null)};}
    Value boolean(bool b) const {return {send(Boolean,nullptr,nullptr,b)};}
    bool truth(Value v) const {return send(Truth,nullptr,nullptr,v.slot)!=0;}
    Value real(double n) const {return {send(Real,nullptr,nullptr,reinterpret_cast<Word>(&n))};}
    double decimal(Value v) const {
        double n=0;
        send(Decimal,nullptr,nullptr,v.slot,reinterpret_cast<Word>(&n));
        return n;
    }
    Value integer(Word n) const {return {send(Integer,nullptr,nullptr,n)};}
    Value string(const char* s) const {return {send(String,s)};}
    Value parse(const char* s) const {return {send(Parse,s)};}
    const char* dump(Value v) const {return reinterpret_cast<const char*>(send(Dump,nullptr,nullptr,v.slot));}
    Value list() const {return {send(List)};}
    Value object() const {return {send(Object)};}
    void append(Value container,Value v) const {send(Append,nullptr,nullptr,container.slot,v.slot);}
    void put(Value container,const char* key,Value v) const {send(Put,key,nullptr,container.slot,v.slot);}
    bool contains(Value v,const char* key) const {return send(Contains,key,nullptr,v.slot)!=0;}
    const char* key(Value v,Word i) const {return reinterpret_cast<const char*>(send(Key,nullptr,nullptr,v.slot,i));}
    const char* type(Value v) const {return reinterpret_cast<const char*>(send(Kind,nullptr,nullptr,v.slot));}
    Value get_or(Value v,const char* key,Value fallback) const {
        if (!contains(v,key)) return fallback;
        return get(v,key);
    }
    Value get(Value v,const char* key) const {return {send(Lookup,key,nullptr,v.slot)};}
    Value at(Value v,Word n) const {return {send(At,nullptr,nullptr,v.slot,n)};}
    Word size(Value v) const {return send(Size,nullptr,nullptr,v.slot);}
    bool present(Value v) const {return send(Present,nullptr,nullptr,v.slot)!=0;}
    Word number(Value v) const {return send(Number,nullptr,nullptr,v.slot);}
    const char* text(Value v) const {return reinterpret_cast<const char*>(send(Text,nullptr,nullptr,v.slot));}
    Value call(const char* service,const char* method,Value args) const {
        return {send(Request,service,method,args.slot)};
    }
    Value call(const char* service,const char* method) const {return call(service,method,list());}
    Value emit(const char* name,Value args,const char* mode="emit") const {
        return {send(Emit,name,mode,args.slot)};
    }
    Value args(Value first) const {auto a=list();append(a,first);return a;}
    Value args(Value first,Value second) const {auto a=args(first);append(a,second);return a;}
    Value serial(const char* name,Value a) const {return emit(name,a,"serial");}
    Value parallel(const char* name,Value a) const {return emit(name,a,"parallel");}
    Value bail(const char* name,Value a) const {return emit(name,a,"bail");}
    Value waterfall(const char* name,Value a) const {return emit(name,a,"waterfall");}
    // Graph declarations run during Describe. Identity is the node ID.
    void graph_field(const char* type,const char* name,const char* kind,
                     const char* initial=nullptr,const char* previous=nullptr) const {
        send(GraphField,type,name,reinterpret_cast<Word>(kind),reinterpret_cast<Word>(initial));
        if (previous) send(GraphRename,type,name,reinterpret_cast<Word>(previous));
    }
    Value graph(const char* root) const {
        auto g=object();
        put(g,"$rutis_graph",integer(1));
        put(g,"root",string(root));
        put(g,"nodes",object());
        return g;
    }
    Value link(const char* id) const {
        auto v=object();
        put(v,"$ref",string(id));
        return v;
    }
    void set_node(Value g,const char* id,const char* type,Value fields) const {
        send(GraphNode,id,type,g.slot,fields.slot);
    }
    Value node(Value g,const char* id) const {
        return get(get(get(g,"nodes"),id),"fields");
    }
    Value follow(Value g,Value ref) const {return node(g,text(get(ref,"$ref")));}
    Value next() const {return {send(Next)};}
    void reply(Value value) const {send(Reply,nullptr,nullptr,value.slot);}
    void fail(const char* message) const {send(Error,message);}
};
}
#endif
