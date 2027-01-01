// Drive the patched major marker across separate Node-API scopes. Exercise
// interruption deterministically, without relying on CPU speed or sleeps.
#define BUILDING_NODE_EXTENSION
#include <node_embedding_api.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>

extern "C" int rutis_v8_weak_v3(int);
extern "C" size_t rutis_v8_budget_v7(int);
extern "C" size_t rutis_v8_epoch_v5(int);
extern "C" void rutis_v8_cancel_v5();
extern "C" size_t rutis_v8_set_v6(int);
extern "C" int rutis_v8_resume_v6(uint64_t,int);
extern "C" int rutis_node_step_v3(napi_env,napi_ref const*,size_t,size_t,uint8_t*,uint64_t*,int*);
extern "C" int rutis_node_step_v2(napi_env,napi_ref const*,size_t,size_t,uint8_t*,uint64_t*);
extern "C" int rutis_node_dense_v2(napi_env,napi_value,int32_t*);

static void require(bool ok,int line) {
    if (!ok) {std::fprintf(stderr,"V8 trial check failed at line %d\n",line);std::abort();}
}
#define CHECK(x) require((x),__LINE__)
using Status=node_embedding_status;
struct Scope {
    node_embedding_runtime rt;
    node_embedding_node_api_scope scope{};
    napi_env env{};
    explicit Scope(node_embedding_runtime r):rt(r) {
        CHECK(node_embedding_runtime_node_api_scope_open(rt,&scope,&env)==Status::kOk);
    }
    ~Scope() {CHECK(node_embedding_runtime_node_api_scope_close(rt,scope)==Status::kOk);}
    napi_value eval(const char* source) {
        napi_value text,out;
        CHECK(napi_create_string_utf8(env,source,NAPI_AUTO_LENGTH,&text)==napi_ok);
        CHECK(napi_run_script(env,text,&out)==napi_ok);
        return out;
    }
};
int main(int argc,char**) {
    const char* argv[]={"rutis-v8-gc","--minor-ms","--max-semi-space-size=2",
        "--minor-ms-min-new-space-capacity-for-concurrent-marking-mb=0",
        "--minor-ms-concurrent-marking-trigger=45","--v8-pool-size=8"};
    int count=argc==1 ? 1 : static_cast<int>(sizeof(argv)/sizeof(argv[0]));
    node_embedding_platform platform{};
    node_embedding_runtime rt{};
    CHECK(node_embedding_platform_create(NODE_EMBEDDING_VERSION,count,argv,nullptr,nullptr,&platform)==Status::kOk);
    CHECK(node_embedding_runtime_create(platform,[](void*,node_embedding_platform,node_embedding_runtime_config c){
        using F=node_embedding_runtime_flags;
        return node_embedding_runtime_config_set_flags(c,F::kNoCreateInspector|F::kNoStartDebugSignalHandler);
    },nullptr,&rt)==Status::kOk);
    napi_ref refs[2]{};
    {
        Scope s(rt);
        int32_t ints[1024];
        CHECK(rutis_node_dense_v2(s.env,s.eval("[1,2,3]"),ints)==3 && ints[2]==3);
        CHECK(rutis_node_dense_v2(s.env,s.eval("[1,,3]"),ints)<0);
        CHECK(rutis_node_dense_v2(s.env,s.eval("[1,-0]"),ints)<0);
        CHECK(rutis_node_dense_v2(s.env,s.eval(
            "Object.defineProperty([1],0,{get(){throw Error('eager')}})"),ints)<0);
        CHECK(rutis_node_dense_v2(s.env,s.eval(
            "Object.defineProperty([1],0,{enumerable:false})"),ints)<0);
        s.eval("globalThis.large=Array.from({length:250000},(_,i)=>({i}));true");
        auto value=s.eval("({token:{}})");
        napi_value token;
        CHECK(napi_get_named_property(s.env,value,"token",&token)==napi_ok);
        CHECK(napi_create_reference(s.env,value,1,&refs[0])==napi_ok);
        CHECK(napi_create_reference(s.env,token,0,&refs[1])==napi_ok);
    }
    uint8_t live[2]{};
    auto step=[&](uint64_t& epoch) {
        Scope s(rt);
        return rutis_node_step_v2(s.env,refs,1,2,live,&epoch);
    };
    auto finish=[&](bool expected) {
        uint64_t epoch=0;
        int steps=0,result;
        do {
            result=step(epoch);
            CHECK(++steps<10000);
        } while (!result);
        CHECK(result==1 && steps>1 && bool(live[1])==expected);
        return steps;
    };
    auto steps=finish(false);
    for (int i=0;i<8;++i) {
        uint64_t abandoned=0;
        for (int tries=0;!abandoned;++tries) {
            CHECK(tries<10000 && !step(abandoned));
        }
        {
            Scope s(rt);
            napi_value root,global;
            CHECK(napi_get_reference_value(s.env,refs[0],&root)==napi_ok);
            CHECK(napi_get_global(s.env,&global)==napi_ok);
            CHECK(napi_set_named_property(s.env,global,"temp",root)==napi_ok);
            s.eval("globalThis.hold=(x=>()=>x)(temp.token);delete globalThis.temp");
        }
        // Discard the stale host decision. A fresh request must finish the
        // interrupted epoch normally before sampling the new hidden root.
        finish(true);
        CHECK(step(abandoned)<0);
        { Scope s(rt);s.eval("delete globalThis.hold"); }
        finish(false);
    }
    {
        Scope s(rt);
        napi_value root,global;
        CHECK(napi_get_reference_value(s.env,refs[0],&root)==napi_ok);
        CHECK(napi_get_global(s.env,&global)==napi_ok);
        CHECK(napi_set_named_property(s.env,global,"temp",root)==napi_ok);
        s.eval("temp.rows=Array(65536).fill(null);temp.rows[64000]=temp.token;"
               "temp.token=null;delete globalThis.temp");
    }
    // A watch reachable only through a conservatively seeded array must
    // appear live in the seeded trial, then dead in the exact retry.
    int pretrace=1,result,turns=0;
    uint64_t epoch=0;
    do {
        Scope scope(rt);
        result=rutis_node_step_v3(scope.env,refs,1,2,live,&epoch,&pretrace);
        CHECK(++turns<10000);
    } while (!result);
    CHECK(result==1 && live[1] && pretrace==2);
    finish(false);
    // Suspend the post-trial epoch immediately before the final safepoint.
    // A plugin turn revives the target. Abandoning that epoch must restore
    // all strong handles even if a collection is forced in the meantime.
    int prepare=-1;
    epoch=0;
    do {
        Scope scope(rt);
        result=rutis_node_step_v3(scope.env,refs,1,2,live,&epoch,&prepare);
        CHECK(++turns<20000);
    } while (!result);
    CHECK(result==2 && epoch);
    {
        Scope s(rt);
        napi_value root,global;
        CHECK(napi_get_reference_value(s.env,refs[0],&root)==napi_ok);
        CHECK(napi_get_global(s.env,&global)==napi_ok);
        CHECK(napi_set_named_property(s.env,global,"reacquired",root)==napi_ok);
    }
    finish(true);
    CHECK(step(epoch)<0);
    { Scope s(rt);s.eval("delete globalThis.reacquired"); }
    finish(false);
    // Objects reachable through only the deferred N-API root appear dead
    // during preparation. A WeakRef read on any intervening JS turn must
    // see the original object. Keep duplicate observers and a keyed cell.
    {
        Scope s(rt);
        rutis_v8_weak_v3(1);
        napi_value root,global;
        CHECK(napi_get_reference_value(s.env,refs[0],&root)==napi_ok);
        CHECK(napi_get_global(s.env,&global)==napi_ok);
        CHECK(napi_set_named_property(s.env,global,"owner",root)==napi_ok);
        s.eval(R"JS(
            globalThis.watch=[];
            globalThis.cancelKey={};
            globalThis.hits=new Set();
            globalThis.err=0;
            globalThis.r=new FinalizationRegistry(i=>{
                if(i<0 || hits.has(i)) ++err;
                hits.add(i);
            });
            owner.items=Array.from({length:32768},(_,i)=>{
                const x={i};
                watch.push(new WeakRef(x),new WeakRef(x));
                r.register(x,i);
                return x;
            });
            r.register(owner.items[0],-1,cancelKey);
            delete globalThis.owner;
            true
        )JS");
    }
    finish(false);
    finish(false);
    auto confirm=[&](bool interrupt) {
        epoch=0;
        int n=0;
        size_t detached=0, checked=0;
        do {
            Scope s(rt);
            result=rutis_node_step_v3(s.env,refs,1,2,live,&epoch,&prepare);
            auto batch=rutis_v8_epoch_v5(0);
            auto seen=rutis_v8_epoch_v5(1);
            CHECK(batch<=2048 && seen<=2048);
            detached+=batch;
            checked+=seen;
            CHECK(++n<20000 && result>=0);
            if(interrupt && detached>8192) break;
        } while(!result);
        CHECK(detached>8192);
        if (!interrupt) CHECK(result==2 && detached==checked && detached>=65536);
        return detached;
    };
    const auto partial=confirm(true);
    {
        Scope s(rt);
        s.eval("if(watch.some((w,i)=>w.deref()?.i!==(i>>1))||hits.size)throw Error('early death')");
        CHECK(rutis_v8_epoch_v5(4)==partial);
    }
    finish(false);
    // One bounded restore followed by reentry must roll back only the suffix.
    auto mid=confirm(false);
    {
        Scope s(rt);
        CHECK(rutis_v8_resume_v6(epoch,0)==1);
        size_t first=rutis_v8_epoch_v5(4);
        CHECK(first<=2048 && first<mid);
        s.eval("if(watch.some(w=>!w.deref())||hits.size)throw Error('mid-undo')");
        CHECK(rutis_v8_epoch_v5(4)+first==mid);
    }
    finish(false);
    auto resumed=confirm(false);
    size_t total=0;
    int phase=0,retraced=0;
    do {
        Scope s(rt);
        phase=rutis_v8_resume_v6(epoch,phase);
        auto stepSize=rutis_v8_epoch_v5(4);
        CHECK(stepSize<=2048);
        total+=stepSize;
        if (phase==2) ++retraced;
        CHECK(retraced<10000);
    } while (phase);
    CHECK(total==resumed && retraced);
    {
        Scope s(rt);
        s.eval("if(watch.some((w,i)=>w.deref()?.i!==(i>>1))||hits.size)throw Error('resume')");
    }
    finish(false);
    const auto cancelled=confirm(false);
    {
        Scope s(rt);
        rutis_v8_cancel_v5();
        CHECK(rutis_v8_epoch_v5(4)==cancelled);
        s.eval("if(!r.unregister(cancelKey)||watch.some(w=>!w.deref()))throw Error('rollback')");
    }
    finish(false);
    auto publish=[&] {
        int count=0;
        do {
            Scope s(rt);
            result=rutis_node_step_v2(s.env,nullptr,0,0,nullptr,&epoch);
            CHECK(++count<10000);
        } while(!result);
        CHECK(result==1);
    };
    // The strong N-API root reappears only in the actual final root scan.
    // Restore every referent before evacuation, then check identity in JS.
    auto revived=confirm(false);
    publish();
    CHECK(rutis_v8_epoch_v5(3)==revived && !rutis_v8_epoch_v5(2));
    {
        Scope s(rt);
        s.eval("if(watch.some((w,i)=>w.deref()?.i!==(i>>1) || w.deref()!==watch[i^1].deref())||hits.size)throw Error('rescue')");
    }
    finish(false);
    auto removed=confirm(false);
    // Insert a *single* late native root among the other dead targets.
    // Both observers and its registration have to agree after evacuation.
    napi_ref survivor{};
    {
        Scope s(rt);
        napi_value root,items,first;
        CHECK(napi_get_reference_value(s.env,refs[0],&root)==napi_ok);
        CHECK(napi_get_named_property(s.env,root,"items",&items)==napi_ok);
        CHECK(napi_get_element(s.env,items,0,&first)==napi_ok);
        CHECK(napi_create_reference(s.env,first,1,&survivor)==napi_ok);
        CHECK(napi_delete_reference(s.env,refs[1])==napi_ok);
        CHECK(napi_delete_reference(s.env,refs[0])==napi_ok);
    }
    publish();
    CHECK(rutis_v8_epoch_v5(2)==removed-3 && rutis_v8_epoch_v5(3)==3);
    {
        Scope s(rt);
        s.eval("if(watch[0].deref()?.i!==0 || watch[1].deref()!==watch[0].deref() || "
               "watch.some((w,i)=>i>=2 && w.deref()!==undefined)||hits.size)throw Error('stale target')");
        CHECK(napi_delete_reference(s.env,survivor)==napi_ok);
    }
    size_t freed=0;
    while(auto pages=rutis_v8_epoch_v5(6)) {CHECK(pages<=8);freed+=pages;}
    CHECK(freed>8 && !rutis_v8_epoch_v5(5));
    // Interleave unregister, an extra major GC and live registrations with
    // staged dead cells. A cursor cannot retain a registry or survive being
    // unlinked as if it were still on the active list.
    {
        Scope s(rt);
        rutis_v8_weak_v3(1);
        s.eval(R"JS(
            globalThis.observed = new Set();
            globalThis.skipped = 0;
            globalThis.cancel = {};
            globalThis.detach = {};
            globalThis.hold = [];
            globalThis.reg = new FinalizationRegistry(i=>{
                if(i<0 || observed.has(i)) skipped++;
                observed.add(i);
            });
            for(let i=0;i<32768;i++) reg.register({},i);
            for(let i=0;i<1024;i++) reg.register({},-1,cancel);
            for(let i=0;i<8192;i++){
                const o={i};
                hold.push(o);
                reg.register(o,-2,detach);
            }
            true
        )JS");
    }
    auto major=[&] {
        uint64_t id=0;
        int status=0,n=0;
        while (!status) {
            Scope scope(rt);
            status=rutis_node_step_v2(scope.env,nullptr,0,0,nullptr,&id);
            CHECK(++n<10000);
        }
        CHECK(status==1);
    };
    auto tick=[&] {
        { Scope s(rt);s.eval("setImmediate(()=>{});true"); }
        bool active=false;
        CHECK(node_embedding_runtime_event_loop_run_no_wait(rt,&active)==Status::kOk);
        Scope scope(rt);
        return rutis_v8_weak_v3(1);
    };
    major();
    CHECK(tick());
    {
        Scope s(rt);
        s.eval("if(observed.size || !reg.unregister(cancel)) throw Error('cancel')");
    }
    major();
    CHECK(tick());
    {
        Scope s(rt);
        s.eval("if(!reg.unregister(detach) || reg.unregister(cancel)) throw Error('detach')");
    }
    int jobs=0;
    do {
        if (++jobs==4) major();
        CHECK(jobs<2000);
    } while(tick());
    {
        Scope s(rt);
        s.eval("if(observed.size!==32768 || skipped || hold[0].i!==0) throw Error('lost cleanup')");
        s.eval("if(hits.size!==32768||err||watch.some(w=>w.deref()!==undefined))throw Error('reuse')");
        rutis_v8_set_v6(2);
        // Retain an old iterator over the table switch. Check both the
        // iteration chain and lookup chains with positive and negative keys.
        s.eval("globalThis.keys=new Set(); for(let i=-8192;i<8192;i++) keys.add(i);"
               "globalThis.it=keys.values(); it.next()");
        for(int i=0;i<8;++i) CHECK(rutis_v8_set_v6(1)==2048);
        s.eval("keys.add(8192); for(let i=-8191;i<=8192;i++)"
               "if(!keys.has(i)||it.next().value!==i) throw Error('stale iterator');"
               "if(!it.next().done || keys.size!==16385) throw Error('size')");
        CHECK(rutis_v8_set_v6(2)==1);
        auto seed=[&] {
            s.eval("keys=new Set();for(let i=0;i<16384;i++) keys.add(i)");
            CHECK(rutis_v8_set_v6(1)==2048);
        };
        seed();
        s.eval("keys.delete(1);keys.add(-1);if(keys.has(1)||!keys.has(-1))throw Error('delete')");
        CHECK(!rutis_v8_set_v6(2));
        seed();
        s.eval("keys.clear();keys.add(9);if(keys.size!==1||!keys.has(9))throw Error('clear')");
        CHECK(!rutis_v8_set_v6(1));
        seed();
        s.eval("globalThis.o={};keys.add(o);if(!keys.has(o))throw Error('tail')");
        CHECK(!rutis_v8_set_v6(2));
        s.eval("keys=new Set([1,{}]);for(let i=2;i<16384;i++)keys.add(i)");
        CHECK(!rutis_v8_set_v6(1));
        CHECK(!rutis_v8_set_v6(2));
        seed();
    }
    major();
    {
        Scope s(rt);
        for(int i=0;i<7;++i) CHECK(rutis_v8_set_v6(1)==2048);
        s.eval("keys.add(16384);if(keys.size!==16385||!keys.has(7))throw Error('relocation')");
        CHECK(rutis_v8_set_v6(2)==1);
        // A fresh LO reservation is invisible to tracing until adoption.
        // Interrupt preparation by clearing the source, then retry with
        // both a GC and an iterator spanning the table switch.
        s.eval("keys=new Set();for(let i=0;i<32768;i++)keys.add(i)");
        CHECK(!rutis_v8_set_v6(1));
        CHECK(rutis_v8_set_v6(5)==256*1024);
        s.eval("keys.clear();keys.add(1)");
        CHECK(!rutis_v8_set_v6(1));
        CHECK(rutis_v8_set_v6(7)>=1);
        s.eval("keys=new Set();for(let i=0;i<32768;i++)keys.add(i);"
               "globalThis.beforeSwitch=keys.values();beforeSwitch.next()");
        CHECK(!rutis_v8_set_v6(1));
    }
    major();
    {
        Scope s(rt);
        size_t total=0,commits=0;
        for(int i=0;i<48 && total<32768;++i) {
            auto bytes=rutis_v8_set_v6(5);
            CHECK(bytes<=256*1024);
            if(bytes) ++commits;
            total+=rutis_v8_set_v6(1);
        }
        CHECK(commits>1 && total==32768 && rutis_v8_set_v6(6)==1);
        s.eval("keys.add(32768);for(let i=1;i<=32768;i++)"
               "if(!keys.has(i)||beforeSwitch.next().value!==i)throw Error('adoption')");
        CHECK(rutis_v8_set_v6(2)==1);
        s.eval(R"JS(
            globalThis.weakGraph=new WeakMap();
            globalThis.firstKey={i:0};
            (()=>{
              let prev=firstKey;
              for(let i=1;i<=8192;i++) {
                const next={i};
                weakGraph.set(prev,next);
                prev=next;
              }
              globalThis.tail=new WeakRef(prev);
              // Nontrivial dead keys survive multiple fixpoint iterations.
              globalThis.dropKeys=[];
              for(let i=0;i<32768;i++) {
                const key={i};
                weakGraph.set(key,{back:key});
                dropKeys.push(key);
              }
            })();
            true
        )JS");
    }
    major();
    {
        Scope s(rt);
        s.eval("dropKeys=null;true");
        rutis_v8_budget_v7(1);
        rutis_v8_budget_v7(2);
    }
    // Interrupt the first isolated ephemeron wave before draining its
    // private segments. Re-register the owner and finish the same trace.
    {
        uint64_t id=0;
        size_t visited=0;
        int status=0,turns=0;
        do {
            Scope s(rt);
            status=rutis_node_step_v2(s.env,nullptr,0,0,nullptr,&id);
            CHECK(++turns<20000 && status>=0);
            auto n=rutis_v8_budget_v7(1);
            CHECK(n<=1024);
            if (n && !visited) {
                rutis_v8_weak_v3(0);
                rutis_v8_weak_v3(1);
            }
            visited+=n;
        } while(!status);
        CHECK(status==1 && visited>=1024);
        std::printf("PASS V8 prepared pages, partial cancellation, adoption across GC, %zu ephemerons\n",visited);
    }
    {
        Scope s(rt);
        s.eval("(()=>{let x=firstKey;for(let i=1;i<=8192;++i){x=weakGraph.get(x);"
               "if(x?.i!==i)throw Error('lost key')}if(tail.deref()!==x)throw Error('tail')})();"
               "firstKey=null;true");
    }
    major();
    major();
    {
        Scope s(rt);
        s.eval("if(tail.deref()!==undefined)throw Error('retained dead chain')");
        CHECK(rutis_v8_budget_v7(7)<=4);
        // Keep an old heap large enough to exercise ordinary compaction,
        // then create holes in many pages at once. Re-read every survivor
        // and object-keyed lookup after each independent evacuation epoch.
        s.eval(R"JS(
            globalThis.padding=new Array(6000000);
            globalThis.records=Array.from({length:640000},(_,i)=>({i,a:i+1,b:i+2,c:i+3}));
            globalThis.saved=[];
            globalThis.locations=new Map();
            for(let i=0;i<records.length;i+=128){
              const x=records[i];
              x.a=x;
              saved.push(new WeakRef(x));
              locations.set(x,i);
            }
            true
        )JS");
    }
    major();
    {
        Scope s(rt);
        s.eval("records=null;true");
    }
    major();
    rutis_v8_budget_v7(5);
    rutis_v8_budget_v7(6);
    rutis_v8_budget_v7(9);
    rutis_v8_budget_v7(10);
    size_t postponed=0,evacuated=0,moved=0;
    for(int i=0;i<5;++i) {
        major();
        CHECK(rutis_v8_budget_v7(7)<=4);
        postponed+=rutis_v8_budget_v7(5);
        evacuated+=rutis_v8_budget_v7(9);
        moved+=rutis_v8_budget_v7(10);
        Scope s(rt);
        s.eval("saved.forEach((w,k)=>{const x=w.deref();if(!x||x.i!==k*128||"
               "x.a!==x||locations.get(x)!==x.i) throw Error('moved edge')});true");
    }
    if (!postponed || !evacuated || !moved)
        std::fprintf(stderr,"page checks %zu %zu %zu\n",postponed,evacuated,moved);
    CHECK(postponed && evacuated && moved);
    std::printf("PASS V8 page budget, %zu candidate deferrals, %zu evacuated pages, %zu live bytes, 5000 alias checks per epoch\n",
                postponed,evacuated,moved);
    {
        Scope s(rt);
        s.eval("padding=null;saved=null;locations=null;true");
        rutis_v8_weak_v3(0);
        std::printf("PASS V8 sliced rollback, mid-undo entry, remark, Set publish, iterator, delete, clear, mixed keys and GC\n");
    }
    CHECK(jobs>=255);
    std::printf("PASS V8 rollback %zu + %zu, rescued %zu, mixed rescue 3, invalidated %zu, freed %zu log pages\n",partial,cancelled,revived,removed-3,freed);
    node_embedding_runtime_delete(rt);
    node_embedding_platform_delete(platform);
    std::printf("PASS V8 %d initial steps, 8 interrupted epochs, hidden roots, conservative array retry, dense guards and staged weak cleanup\n",steps);
}
