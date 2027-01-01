// Exercise the dry marker in isolation, including its restoration paths.
#include <Python.h>
#include <cstdio>
#include <chrono>
#include <algorithm>
#include <string>
extern "C" size_t rutis_python_pages_v3(int);
extern "C" void rutis_python_counts_v4(size_t*,size_t*,size_t*);
extern "C" int rutis_python_step_v3(void**,PyObject* const*,Py_ssize_t,visitproc,void*,size_t,uint64_t,void**,size_t*);
extern "C" void rutis_python_arm_v3(void*);
extern "C" int rutis_python_commit_v3(void**,void**);
extern "C" int rutis_python_discard_v3(void**);
extern "C" int rutis_python_release_v3(void**,size_t,size_t*);
extern "C" uint64_t rutis_python_epoch_v2();
extern "C" int rutis_python_step_v2(void**,PyObject* const*,Py_ssize_t,visitproc,void*,size_t,uint64_t);
struct Check { PyObject* token; int hits; };
static int record(PyObject* child,void* data) {
    auto* check=static_cast<Check*>(data);
    if (child==check->token) ++check->hits;
    return 0;
}
int main(int argc,char** argv) {
    Py_Initialize();
    auto* module=PyImport_AddModule("__main__");
    auto* ns=PyModule_GetDict(module);
    auto run=[](const char* script) {
        if (PyRun_SimpleString(script)) std::abort();
    };
    run("import gc, weakref, functools\n"
        "class Holder:\n    __slots__=('token','__weakref__')\n"
        "class End:\n    def __del__(self): pass\n"
        "h=Holder()\n"
        "h.token=object()\n"
        "w=weakref.ref(h)\n"
        "x=[h]\nx.append(x)\ndel h\ngc.collect()\n");
    // The dictionary entry simulates the one host root subtracted by the probe.
    auto* x=PyDict_GetItemString(ns,"x");
    Check check{PyObject_GetAttrString(PyList_GetItem(x,0),"token"),0};
    auto probe=[&](int expected,bool ok=true) {
        auto ref=Py_REFCNT(x);
        check.hits=0;
        void* cursor=nullptr;
        int result,steps=0;
        auto epoch=rutis_python_epoch_v2();
        do {
            result=rutis_python_step_v2(&cursor,&x,1,record,&check,4096,epoch);
            if (++steps>10000 || Py_REFCNT(x)!=ref || !PyObject_GC_IsTracked(x)) std::abort();
        } while (!result);
        if (cursor) std::abort();
        result=result==1;
        if (result!=ok || check.hits!=expected || Py_REFCNT(x)!=ref || !PyObject_GC_IsTracked(x))
            std::abort();
        return steps;
    };
    for(int i=0;i<1000;++i) {
        probe(1);
        run("pin=functools.partial(id,w())");
        probe(0);
        run("del pin");
        if (!(i%20)) run("gc.collect();assert w() is x[0] and x[1] is x");
    }
    run("gc.freeze()");
    probe(0,false);
    run("gc.unfreeze(); x.append([[x[0]] for _ in range(70000)])");
    run("x.append([x[0]]*300000);x.append({i:x[0] for i in range(100000)})");
    if (probe(1)<200) std::abort();
    void* interrupted=nullptr;
    auto epoch=rutis_python_epoch_v2();
    if (rutis_python_step_v2(&interrupted,&x,1,record,&check,20000,epoch)!=0) std::abort();
    auto* extra=PyThreadState_New(PyThreadState_GetInterpreter(PyThreadState_Get()));
    if (!extra || rutis_python_epoch_v2()!=0) std::abort();
    PyThreadState_Clear(extra);
    PyThreadState_Delete(extra);
    if (rutis_python_step_v2(&interrupted,&x,1,record,&check,4096,epoch)!=-1 || interrupted)
        std::abort();
    epoch=rutis_python_epoch_v2();
    if (rutis_python_step_v2(&interrupted,&x,1,record,&check,20000,epoch)!=0) std::abort();
    for (int i=0; i<70; ++i) {
        if (rutis_python_step_v2(&interrupted,&x,1,record,&check,2000,epoch)!=0) std::abort();
    }
    run("x.pop();x.pop();x.pop();gc.collect()");
    if (rutis_python_discard_v3(&interrupted) || !interrupted) std::abort();
    while (!rutis_python_discard_v3(&interrupted)) {}
    if (rutis_python_step_v2(&interrupted,nullptr,0,nullptr,nullptr,0,0)!=-1 || interrupted) std::abort();
    probe(1);
    run("pin=End(); pin.value=w(); x.append(pin); del pin");
    probe(0);
    run("x.pop(); del x;gc.collect();assert w() is None");
    // Plan on an exact list. Its dictionary slot simulates the bridge pin.
    // An additional reference makes it live, so there must be no plan.
    run("seen=set()\nrows=[set() for _ in range(8192)]\n"
        "watch=[weakref.ref(v,lambda _,i=i:seen.add(i)) for i,v in enumerate(rows)]\n"
        "alias=rows");
    double longest=0, tail=0;
    size_t slices=0;
    auto planRows=[&](size_t& bytes) {
        auto* rows=PyDict_GetItemString(ns,"rows");
        void *cursor=nullptr,*plan=nullptr;
        int result;
        auto generation=rutis_python_epoch_v2();
        do {
            auto start=std::chrono::steady_clock::now();
            result=rutis_python_step_v3(&cursor,&rows,1,record,&check,8192,generation,&plan,&bytes);
            tail=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-start).count();
            longest=std::max(longest,tail);
            ++slices;
        } while (!result);
        if (result!=1 || cursor) std::abort();
        return plan;
    };
    size_t bytes=0;
    if (planRows(bytes)) std::abort();
    run("del alias");
    void *plan=planRows(bytes),*queue=nullptr;
    if (!plan || bytes>12000) std::abort();
    rutis_python_arm_v3(plan);
    if (PyDict_DelItemString(ns,"rows")) std::abort();
    if (!rutis_python_commit_v3(&plan,&queue) || !queue || plan) std::abort();
    run("assert not seen and all(r() is not None for r in watch)\n"
        "held=watch[0](); held.add(42)");
    size_t total=0,turns=0;
    while (queue) {
        size_t weak=0;
        int done=rutis_python_release_v3(&queue,2048,&weak);
        if (weak>128 || !weak || done!=!queue) std::abort();
        total+=weak;
        if (!turns++) run("gc.collect();assert len(seen)==128");
    }
    if (turns!=64 || total!=8192) std::abort();
    run("assert len(seen)==8191 and 0 not in seen and watch[0]() is held and held=={42}\n"
        "del held;assert len(seen)==8192 and not any(r() is not None for r in watch)");
    // A private list/dict cycle, duplicate edge and tuple per row.
    // Obtain an extra root from gc.get_objects after planning and verify
    // the second ownership check vetoes dismantling that particular cycle.
    run("def component(i):\n"
        "    child={'index':i}; row=[child,child,(i,)]\n"
        "    child['parent']=row; return row\n"
        "rows=[component(i) for i in range(4096)]");
    plan=planRows(bytes);
    if (!plan || bytes>12000) std::abort();
    rutis_python_arm_v3(plan);
    if (PyDict_DelItemString(ns,"rows") ||
        !rutis_python_commit_v3(&plan,&queue) || !queue) std::abort();
    run("own=next(o for o in gc.get_objects() if type(o) is dict and o.get('index')==3999 and 'parent' in o)");
    while (queue) {
        size_t weak=0;
        rutis_python_release_v3(&queue,2048,&weak);
    }
    size_t components,links,spent;
    rutis_python_counts_v4(&components,&links,&spent);
    if (components!=4095 || links!=4095) std::abort();
    run("assert own['parent'][0] is own['parent'][1] is own; del own; gc.collect()");
    // An invalidated, unarmed plan cannot take an unrelated deallocation.
    run("rows=[set() for _ in range(4096)]");
    plan=planRows(bytes);
    if (!plan) std::abort();
    run("del rows;gc.collect()");
    if (rutis_python_commit_v3(&plan,&queue) || plan || queue) std::abort();
    // Explicit collection must reclaim cycles across automatic old pages.
    rutis_python_pages_v3(1);
    run("a=Holder(); b=Holder(); a.token=b; b.token=a; both=weakref.ref(a)\n"
        "gc.collect(); rows=[[i] for i in range(300000)]\n"
        "assert both() is a; del a,b; gc.collect(); assert both() is None; del rows");
    if (!rutis_python_pages_v3(0)) std::abort();
    if (argc==2) {
        auto n=std::strtoull(argv[1],nullptr,10);
        if (!n || n>10000000) return 2;
        auto src="rows=[{} for i in range("+std::to_string(n)+")]\nrows.extend(rows)";
        run(src.c_str());
        longest=tail=0;
        slices=0;
        auto t=std::chrono::steady_clock::now();
        if (planRows(bytes) || bytes<(n+1)*20 || bytes>21*n+12000) std::abort();
        double seconds=std::chrono::duration<double>(std::chrono::steady_clock::now()-t).count();
        std::printf("TABLE %llu dicts %zu bytes %.3f seconds\n",n,bytes,seconds);
        std::printf("SLICES %zu max %.4f ms last %.4f ms\n",slices,longest,tail);
        run("del rows");
    }
    Py_DECREF(check.token);
    if (Py_FinalizeEx()<0) return 1;
    std::puts("PASS CPython 1000 traversals with and without external roots, freeze, sliced large graph, cancellation, finalizer, paged old generation 8192 weak callbacks and 4096 cyclic components");
}
