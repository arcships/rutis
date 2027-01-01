#define PY_SSIZE_T_CLEAN
#include <Python.h>
#include "views.hpp"
#include "gc_timing.hpp"
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <utility>

namespace rutis::embedded {
namespace {
std::atomic_uint interpreters{};
struct Main {
    PyThreadState* state{};
    Main() {
        if (Py_IsInitialized()) throw std::runtime_error("CPython already owned by another host");
        PyConfig cfg;
        PyConfig_InitIsolatedConfig(&cfg);
        cfg.site_import=0;
        cfg.write_bytecode=0;
        cfg.install_signal_handlers=0;
        auto home=std::getenv("RUTIS_PYTHON_HOME");
        auto status=home ? PyConfig_SetBytesString(&cfg,&cfg.home,home) : PyStatus_Ok();
        if (!PyStatus_Exception(status)) status=Py_InitializeFromConfig(&cfg);
        PyConfig_Clear(&cfg);
        if (PyStatus_Exception(status))
            throw std::runtime_error(status.err_msg ? status.err_msg : "CPython initialization failed");
        state=PyEval_SaveThread();
    }
    ~Main() {
        // A C++ view can survive Host::shutdown. Never finalize CPython under
        // a late lease. The process may still own views in static objects.
        for (unsigned i=0;i<500 && interpreters.load();++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        if (interpreters.load()) return;
        PyEval_RestoreThread(state);
        Py_FinalizeEx();
    }
};
struct Drop { void operator()(PyObject* obj) const {Py_DECREF(obj);} };
using Ref=std::unique_ptr<PyObject,Drop>;
[[noreturn]] void fail() {
    Ref ex(PyErr_GetRaisedException());
    Ref msg(ex ? PyObject_Str(ex.get()) : nullptr);
    const char* text=msg ? PyUnicode_AsUTF8(msg.get()) : nullptr;
    PyErr_Clear();
    throw std::runtime_error(text ? text : "Python package failed");
}
struct Release {
    PyThreadState* state=PyEval_SaveThread();
    ~Release(){PyEval_RestoreThread(state);}
};
// Each interpreter owns a distinct exporter type. Only byte storage and
// its lifetime token cross threads, never a Python object API.
struct Exporter {
    PyObject_HEAD
    Value* view;
};
int expose(PyObject* obj,Py_buffer* out,int flags) {
    auto& v=*reinterpret_cast<Exporter*>(obj)->view;
    return PyBuffer_FillInfo(out,obj,v.buffer_data(),static_cast<Py_ssize_t>(v.size()),0,flags);
}
void dropView(PyObject* obj) {
    auto* type=Py_TYPE(obj);
    delete reinterpret_cast<Exporter*>(obj)->view;
    type->tp_free(obj);
    Py_DECREF(type);
}
PyObject* exporterType() {
    static PyType_Slot slots[]={
        {Py_bf_getbuffer,reinterpret_cast<void*>(expose)},
        {Py_tp_dealloc,reinterpret_cast<void*>(dropView)},
        {0,nullptr}
    };
    PyType_Spec spec={"rutis.Buffer",sizeof(Exporter),0,
        Py_TPFLAGS_DEFAULT|Py_TPFLAGS_DISALLOW_INSTANTIATION,slots};
    return PyType_FromSpec(&spec);
}
Ref checked(PyObject* p) {
    if (!p) fail();
    return Ref(p);
}
std::string asString(PyObject* v) {
    Py_ssize_t n=0;
    auto* p=PyUnicode_AsUTF8AndSize(v,&n);
    if (!p) fail();
    return {p,static_cast<size_t>(n)};
}
Ref unicode(const std::string& s) {
    return checked(PyUnicode_FromStringAndSize(s.data(),s.size()));
}
struct PyValues {
    PyObject* type{};
    Engine* engine{};
    PyThreadState* child{};
    PyObject* globals{};
    Nodes nodes;
    struct Token { Proxy* proxy; Py_ssize_t internal=0; };
    mutable std::unordered_map<PyObject*,Token> tokens;
    PyObject* builtin(const char* name) const {
        auto* fn=PyDict_GetItemString(globals,name);
        if (!fn) throw std::runtime_error("missing view bridge");
        return fn;
    }
    static void discard(PyObject* cap) {
        if (auto* values=static_cast<const PyValues*>(PyCapsule_GetContext(cap)))
            values->tokens.erase(cap);
        delete static_cast<Proxy*>(PyCapsule_GetPointer(cap,"rutis.view"));
    }
    Ref viewTo(const Value& v) const {
        auto n=nodeOf(v);
        if (n->owner==engine) return Ref(Py_NewRef(static_cast<PyObject*>(n->native)));
        if (n->string()) {
            if (n->kind==PortValue::Latin1) return checked(PyUnicode_DecodeLatin1(
                static_cast<const char*>(n->chars),n->length,nullptr));
            return checked(PyUnicode_FromKindAndData(PyUnicode_2BYTE_KIND,n->chars,n->length));
        }
        auto id=checked(PyLong_FromUnsignedLongLong(n->id));
        auto found=checked(PyObject_CallOneArg(builtin("_find"),id.get()));
        if (found.get()!=Py_None) return found;
        auto proxy=std::make_unique<Proxy>(v,engine);
        auto cap=checked(PyCapsule_New(proxy.get(),"rutis.view",discard));
        auto* p=proxy.release();
        if (PyCapsule_SetContext(cap.get(),const_cast<PyValues*>(this))<0) fail();
        tokens.emplace(cap.get(),Token{p});
        if (n->kind==PortValue::JsText) {
            auto size=checked(PyLong_FromSize_t(n->length));
            return checked(PyObject_CallFunctionObjArgs(builtin("_Text"),cap.get(),size.get(),nullptr));
        }
        auto array=n->kind==PortValue::Array ? Py_True : Py_False;
        return checked(PyObject_CallFunctionObjArgs(builtin("_wrap"),id.get(),array,cap.get(),nullptr));
    }
    Value borrow(PyObject* x,PortValue::Kind kind) {
        auto key=reinterpret_cast<uintptr_t>(x);
        auto& cached=nodes[key];
        if (auto found=cached.lock()) return detail::LiveAccess::wrap(found);
        auto n=std::make_shared<PortValue>(kind);
        n->native=x;
        n->owner=engine;
        if (n->string()) n->length=PyUnicode_GET_LENGTH(x);
        else n->operation=[this,x](const std::string& op,const Value& key,const Value& value) {
            struct Attached {
                PyThreadState* child;
                ~Attached(){PyEval_ReleaseThread(child);}
            } attached{child};
            PyEval_AcquireThread(child);
            auto action=unicode(op),k=to(key),v=to(value);
            auto result=checked(PyObject_CallFunctionObjArgs(builtin("_operate"),x,
                action.get(),k.get(),v.get(),nullptr));
            return from(result.get(),0,op=="get" || op=="pop" || op=="shift");
        };
        n->lifetime=engine->retain([this,x,key] {
            PyEval_AcquireThread(child);
            auto it=nodes.find(key);
            if (it!=nodes.end() && it->second.expired()) nodes.erase(it);
            Py_DECREF(x);
            PyEval_ReleaseThread(child);
        });
        Py_INCREF(x);
        if (n->string()) n->chars=PyUnicode_DATA(x);
        cached=n;
        return detail::LiveAccess::wrap(n);
    }
    Ref to(const Value& v,unsigned depth=0) const {
        if (depth>64) throw std::runtime_error("package value nested too deep");
        if (v.is_live()) return viewTo(v);
        if (v.is_null()) return Ref(Py_NewRef(Py_None));
        if (v.is_bool()) return checked(PyBool_FromLong(v.get<bool>()));
        if (v.is_unsigned()) return checked(PyLong_FromUnsignedLongLong(v.get<uint64_t>()));
        if (v.is_number_integer()) return checked(PyLong_FromLongLong(v.get<int64_t>()));
        if (v.is_number_float()) return checked(PyFloat_FromDouble(v.get<double>()));
        if (v.is_string()) return unicode(v.text());
        if (v.is_buffer()) {
            if (!type) throw std::runtime_error("Python package is shutting down");
            detail::BufferAccess::watch(v,engine->consumer);
            auto owner=checked(PyType_GenericAlloc(reinterpret_cast<PyTypeObject*>(type),0));
            reinterpret_cast<Exporter*>(owner.get())->view=new Value(v);
            return checked(PyMemoryView_FromObject(owner.get()));
        }
        if (v.is_array()) {
            auto list=checked(PyList_New(v.size()));
            Py_ssize_t i=0;
            for (const auto& item:v) {
                auto child=to(item,depth+1);
                PyList_SET_ITEM(list.get(),i,child.release());
                ++i;
            }
            return list;
        }
        if (v.is_object()) {
            auto dict=checked(PyDict_New());
            for (const auto& [key,item]:v.items()) {
                auto name=unicode(key), child=to(item,depth+1);
                if (PyDict_SetItem(dict.get(),name.get(),child.get())<0) fail();
            }
            return dict;
        }
        throw std::runtime_error("unsupported package value");
    }
    Value bytes(PyObject* obj) const {
        Py_buffer info{};
        if (PyObject_GetBuffer(obj,&info,PyBUF_FULL_RO)<0) fail();
        struct Unpin { Py_buffer* info; ~Unpin(){PyBuffer_Release(info);} } unpin{&info};
        if (info.itemsize!=1) throw std::runtime_error("expected byte view");
        auto* base=PyMemoryView_Check(obj) ? PyMemoryView_GET_BASE(obj) : obj;
        const auto n=static_cast<size_t>(info.len);
        if (!PyBuffer_IsContiguous(&info,'C')) {
            auto result=Value::buffer(n);
            if (PyBuffer_ToContiguous(result.buffer_data(),&info,info.len,'C')<0) fail();
            return result;
        }
        if (base && Py_TYPE(base)==reinterpret_cast<PyTypeObject*>(type) && !info.readonly) {
            auto& v=*reinterpret_cast<Exporter*>(base)->view;
            auto offset=reinterpret_cast<uintptr_t>(info.buf)-reinterpret_cast<uintptr_t>(v.buffer_data());
            return v.slice(offset,n);
        }
        if (n && base && PyByteArray_CheckExact(base) && !info.readonly) {
            // Pin the bytearray itself. The caller may immediately release
            // its own memoryview. Py_buffer blocks relocation while borrowed.
            auto pin=std::make_shared<Py_buffer>();
            if (PyObject_GetBuffer(base,pin.get(),PyBUF_WRITABLE)<0) fail();
            std::shared_ptr<void> lease;
            try {
                lease=engine->retain([pin,state=child] {
                    PyEval_AcquireThread(state);
                    PyBuffer_Release(pin.get());
                    PyEval_ReleaseThread(state);
                });
            } catch (...) {
                PyBuffer_Release(pin.get());
                throw;
            }
            auto offset=reinterpret_cast<uintptr_t>(info.buf)-reinterpret_cast<uintptr_t>(pin->buf);
            auto total=static_cast<size_t>(pin->len);
            if (offset>total || n>total-offset) throw std::runtime_error("invalid bytearray view");
            return detail::BufferAccess::wrap(std::move(lease),static_cast<uint8_t*>(info.buf),n,engine->origin.lock());
        }
        // Immutable bytes, readonly views and arbitrary third-party exporters
        // must not turn into writable aliases or cross interpreter lifetimes.
        auto result=Value::buffer(n);
        if (n) std::memcpy(result.buffer_data(),info.buf,n);
        return result;
    }
    void seed(PyObject* obj,const Value& arg,ReadScope& scope) {
        if (!PyList_CheckExact(obj) && !PyDict_CheckExact(obj)) return;
        auto n=nodeOf(arg);
        if (n->owner!=engine) return;
        if (PyList_CheckExact(obj)) {
            auto count=PyList_GET_SIZE(obj);
            if (count>1024) return;
            auto w=std::make_shared<ReadWindow>();
            w->integers.reserve(count);
            for (Py_ssize_t i=0;i<count;++i) {
                auto* x=PyList_GET_ITEM(obj,i);
                if (!PyLong_CheckExact(x)) return;
                int overflow=0;
                auto k=PyLong_AsLongLongAndOverflow(x,&overflow);
                if (overflow || k<INT32_MIN || k>INT32_MAX) return;
                w->integers.push_back(static_cast<int32_t>(k));
            }
            scope.publish(n,std::move(w));
        } else {
            if (PyDict_Size(obj)>16) return;
            auto w=std::make_shared<ReadWindow>();
            w->fields=Value::object();
            PyObject *key,*v;
            Py_ssize_t pos=0;
            while (PyDict_Next(obj,&pos,&key,&v)) {
                if (!PyUnicode_CheckExact(key) || PyUnicode_GET_LENGTH(key)>96) return;
                if (PyLong_CheckExact(v)) {
                    int overflow=0;
                    PyLong_AsLongLongAndOverflow(v,&overflow);
                    if (overflow) return;
                } else if (v!=Py_None && !PyBool_Check(v) && !PyFloat_CheckExact(v) &&
                           !(PyUnicode_CheckExact(v) && PyUnicode_GET_LENGTH(v)<=96)) return;
                try {w->fields[asString(key)]=from(v);}
                catch (const std::runtime_error&) {PyErr_Clear();return;}
            }
            scope.publish(n,std::move(w));
        }
    }
    static bool preferView(PyObject* x) {
        return PyDict_CheckExact(x) || PyList_CheckExact(x) || PyTuple_CheckExact(x) ||
               (PyUnicode_CheckExact(x) && PyUnicode_GET_LENGTH(x)>=4096);
    }
    Value from(PyObject* x,unsigned depth=0,bool live=false) {
        if (depth>64) throw std::runtime_error("package value nested too deep");
        if (x==Py_None) return nullptr;
        if (PyBool_Check(x)) return x==Py_True;
        if (PyLong_Check(x)) {
            int overflow=0;
            auto i=PyLong_AsLongLongAndOverflow(x,&overflow);
            if (overflow>0) {
                auto u=PyLong_AsUnsignedLongLong(x);
                if (PyErr_Occurred()) fail();
                return u;
            }
            if (overflow<0 || PyErr_Occurred()) throw std::runtime_error("integer outside 64-bit range");
            return i;
        }
        if (PyFloat_Check(x)) return PyFloat_AS_DOUBLE(x);
        if (PyUnicode_Check(x)) {
            if (live && PyUnicode_CheckExact(x) && PyUnicode_GET_LENGTH(x)>=256) {
                if (PyUnicode_KIND(x)==PyUnicode_1BYTE_KIND) return borrow(x,PortValue::Latin1);
                if (PyUnicode_KIND(x)==PyUnicode_2BYTE_KIND) return borrow(x,PortValue::Utf16);
            }
            return asString(x);
        }
        if (Py_IS_TYPE(x,reinterpret_cast<PyTypeObject*>(builtin("_Export")))) {
            auto obj=checked(PyObject_GetAttrString(x,"value"));
            return from(obj.get(),depth+1,true);
        }
        if (Py_IS_TYPE(x,reinterpret_cast<PyTypeObject*>(builtin("_Text"))) ||
            Py_IS_TYPE(x,reinterpret_cast<PyTypeObject*>(builtin("_Map"))) ||
            Py_IS_TYPE(x,reinterpret_cast<PyTypeObject*>(builtin("_List")))) {
            auto cap=checked(PyObject_GetAttrString(x,"_cap"));
            auto* proxy=static_cast<Proxy*>(PyCapsule_GetPointer(cap.get(),"rutis.view"));
            if (!proxy) fail();
            return proxy->handle();
        }
        if (live && PyList_CheckExact(x)) return borrow(x,PortValue::Array);
        if (live && PyDict_CheckExact(x)) return borrow(x,PortValue::Record);
        if (PyObject_CheckBuffer(x)) return bytes(x);
        if (PyList_Check(x) || PyTuple_Check(x)) {
            auto result=Value::array();
            auto n=PySequence_Fast_GET_SIZE(x);
            for (Py_ssize_t i=0;i<n;++i) result.push_back(from(PySequence_Fast_GET_ITEM(x,i),depth+1,live));
            return result;
        }
        if (PyDict_Check(x)) {
            auto result=Value::object();
            Py_ssize_t i=0;
            PyObject *k,*v;
            while (PyDict_Next(x,&i,&k,&v)) {
                if (!PyUnicode_Check(k)) throw std::runtime_error("expected string key");
                result[asString(k)]=from(v,depth+1);
            }
            return result;
        }
        throw std::runtime_error("unsupported package value");
    }
};
class Python final : public Engine {
    PyThreadState* parent{};
    PyThreadState* child{};
    PyObject* globals{};
    struct Attached {
        PyThreadState* thread;
        explicit Attached(PyThreadState* state):thread(state){PyEval_AcquireThread(thread);}
        ~Attached(){PyEval_ReleaseThread(thread);}
    };
    PyValues values;
    static PyObject* allocate(PyObject* self,PyObject* arg) {
        auto* me=static_cast<Python*>(PyCapsule_GetPointer(self,"rutis"));
        if (!me) return nullptr;
        auto n=PyLong_AsSize_t(arg);
        if (PyErr_Occurred()) return nullptr;
        try {
            if (n>0x7fffffff) throw std::runtime_error("invalid buffer length");
            return me->values.to(Value::buffer(n)).release();
        } catch (const std::exception& e) {
            PyErr_SetString(PyExc_RuntimeError,e.what());
            return nullptr;
        }
    }
    // Keep the original view alive and revalidate the read ticket per step.
    // If a writer revokes the window, resume at the same index via __getitem__.
    struct Cursor {
        PyObject_HEAD
        PyObject *seq,*cap;
        Proxy* proxy;
        Py_ssize_t i;
    };
    static int visitCursor(PyObject* obj,visitproc visit,void* arg) {
        auto* c=reinterpret_cast<Cursor*>(obj);
        Py_VISIT(c->seq);
        Py_VISIT(c->cap);
        return 0;
    }
    static int clearCursor(PyObject* obj) {
        auto* c=reinterpret_cast<Cursor*>(obj);
        Py_CLEAR(c->seq);
        Py_CLEAR(c->cap);
        return 0;
    }
    static void dropCursor(PyObject* obj) {
        PyObject_GC_UnTrack(obj);
        clearCursor(obj);
        auto* type=Py_TYPE(obj);
        type->tp_free(obj);
        Py_DECREF(type);
    }
    static PyObject* nextItem(PyObject* obj) {
        auto* c=reinterpret_cast<Cursor*>(obj);
        if (!c->seq) return nullptr;
        if (c->proxy->from->owner!=std::this_thread::get_id()) {
            PyErr_SetString(PyExc_RuntimeError,"invalid view access");
            return nullptr;
        }
        if (auto* w=c->proxy->window()) {
            if (static_cast<size_t>(c->i)<w->integers.size())
                return PyLong_FromLong(w->integers[c->i++]);
        } else {
            Ref key(PyLong_FromSsize_t(c->i));
            if (!key) return nullptr;
            if (auto* x=PyObject_GetItem(c->seq,key.get())) {++c->i;return x;}
            if (!PyErr_ExceptionMatches(PyExc_IndexError)) return nullptr;
            PyErr_Clear();
        }
        clearCursor(obj);
        return nullptr;
    }
    static PyObject* iterate(PyObject* self,PyObject* seq) {
        auto* me=static_cast<Python*>(PyCapsule_GetPointer(self,"rutis"));
        if (!me) return nullptr;
        Ref cap(PyObject_GetAttrString(seq,"_cap"));
        if (!cap) return nullptr;
        auto* proxy=static_cast<Proxy*>(PyCapsule_GetPointer(cap.get(),"rutis.view"));
        if (!proxy) return nullptr;
        auto* type=reinterpret_cast<PyTypeObject*>(me->cursor);
        auto* c=reinterpret_cast<Cursor*>(type->tp_alloc(type,0));
        if (!c) return nullptr;
        c->seq=Py_NewRef(seq);
        c->cap=cap.release();
        c->proxy=proxy;
        c->i=0;
        return reinterpret_cast<PyObject*>(c);
    }
    PyObject* cursor{};
    static PyObject* accessHost(PyObject* self,PyObject* argv) {
        auto* me=static_cast<Python*>(PyCapsule_GetPointer(self,"rutis"));
        if (!me) return nullptr;
        try {
            if (me->owner!=std::this_thread::get_id() || PyTuple_GET_SIZE(argv)!=4)
                throw std::runtime_error("invalid view access");
            auto* cap=PyTuple_GET_ITEM(argv,0);
            auto* p=static_cast<Proxy*>(PyCapsule_GetPointer(cap,"rutis.view"));
            if (!p) return nullptr;
            auto op=asString(PyTuple_GET_ITEM(argv,1));
            auto key=me->values.from(PyTuple_GET_ITEM(argv,2));
            // A hit is local and requires no owner work or GIL hand-off.
            if (op=="get" && key.is_number_integer())
                if (auto* hit=p->cached(key.get<uint64_t>())) return me->values.to(*hit).release();
            auto value=me->values.from(PyTuple_GET_ITEM(argv,3),0,op=="set" || op=="insert");
            Value result;
            { Release release; result=p->invoke(op,key,value); }
            return me->values.to(result).release();
        } catch (const std::exception& e) {
            PyErr_SetString(PyExc_RuntimeError,e.what());
            return nullptr;
        }
    }
    template<bool Live>
    static PyObject* callHost(PyObject* self,PyObject* argv) {
        auto* me=static_cast<Python*>(PyCapsule_GetPointer(self,"rutis"));
        if (!me) return nullptr;
        try {
            if (me->owner!=std::this_thread::get_id())
                throw std::runtime_error("no active package invocation");
            auto n=PyTuple_GET_SIZE(argv);
            if (n<2) throw std::runtime_error("expected service and method");
            auto service=asString(PyTuple_GET_ITEM(argv,0));
            auto method=asString(PyTuple_GET_ITEM(argv,1));
            auto args=Value::array();
            Transfer mode;
            { Release release; me->flush(); mode=me->policy(service,method,Live); }
            if (mode==Transfer::Automatic) detail::LiveAccess::requestAdaptiveReply(args);
            for (Py_ssize_t i=2;i<n;++i) {
                auto* item=PyTuple_GET_ITEM(argv,i);
                bool live=mode==Transfer::View || (mode==Transfer::Automatic && PyValues::preferView(item));
                args.push_back(me->values.from(item,0,live));
            }
            Value result;
            {
                ReadScope scope;
                if (mode==Transfer::Automatic)
                    for (Py_ssize_t i=2;i<n;++i) me->values.seed(PyTuple_GET_ITEM(argv,i),args.at(i-2),scope);
                Release release;
                result=me->call(service,method,args);
            }
            return me->values.to(result).release();
        } catch (const std::exception& e) {
            PyErr_SetString(PyExc_RuntimeError,e.what());
            return nullptr;
        }
    }
    Value run(const char* function,const std::string& a,const std::string& b,const Value& arg) {
        auto* fn=PyDict_GetItemString(globals,function);
        if (!fn) throw std::runtime_error("missing Python bridge");
        auto x=unicode(a), y=unicode(b), z=values.to(arg);
        auto result=checked(PyObject_CallFunctionObjArgs(fn,x.get(),y.get(),z.get(),nullptr));
        return values.from(result.get(),0,adaptiveReply && PyValues::preferView(result.get()));
    }
public:
    Python() {
        parent=PyThreadState_New(PyInterpreterState_Main());
        if (!parent) throw std::runtime_error("cannot attach to CPython");
        PyEval_AcquireThread(parent);
        PyInterpreterConfig config=_PyInterpreterConfig_INIT;
        auto status=Py_NewInterpreterFromConfig(&child,&config);
        if (PyStatus_Exception(status)) {
            if (!PyThreadState_GetUnchecked()) PyEval_AcquireThread(parent);
            PyThreadState_Clear(parent);
            PyThreadState_DeleteCurrent();
            throw std::runtime_error(status.err_msg ? status.err_msg : "cannot create subinterpreter");
        }
        PyEval_ReleaseThread(child);
        values.engine=this;
        values.child=child;
        ++interpreters;
    }
    bool pythonHeap() const override {return true;}
    void collect() override {
        Attached hold(child);
        Pause stop("python-cycle");
        PyGC_Collect();
    }
    void retire() noexcept override {
        // Drop references held by retired entry modules, including a view
        // returned to its own producer via a third language.
        Attached hold(child);
        if (globals) {
            auto* fn=PyDict_GetItemString(globals,"_retire");
            if (fn) {
                Ref result(PyObject_CallNoArgs(fn));
                if (!result) PyErr_Clear();
            }
        }
    }
    ~Python() override {
        PyEval_AcquireThread(child);
        Py_CLEAR(globals);
        Py_CLEAR(cursor);
        Py_CLEAR(values.type);
        Py_EndInterpreter(child);
        PyEval_AcquireThread(parent);
        PyThreadState_Clear(parent);
        PyThreadState_DeleteCurrent();
        --interpreters;
    }
    Value open(const Spec& spec) override {
        Attached hold(child);
        if (globals) return run("_load",spec.alias,spec.module,spec.root);
        if (Pause::log()) {
            static PyMethodDef timer={"_gc",[](PyObject*,PyObject* args)->PyObject* {
                if (PyTuple_GET_SIZE(args)>0 && PyUnicode_Check(PyTuple_GET_ITEM(args,0))) {
                    auto* phase=PyTuple_GET_ITEM(args,0);
                    if (PyUnicode_CompareWithASCIIString(phase,"start")==0) Pause::native("cpython-gc",true);
                    if (PyUnicode_CompareWithASCIIString(phase,"stop")==0) Pause::native("cpython-gc",false);
                }
                Py_RETURN_NONE;
            },METH_VARARGS,nullptr};
            auto module=checked(PyImport_ImportModule("gc"));
            auto list=checked(PyObject_GetAttrString(module.get(),"callbacks"));
            auto callback=checked(PyCFunction_New(&timer,nullptr));
            if (PyList_Append(list.get(),callback.get())<0) fail();
        }
        static PyMethodDef def={"call",callHost<false>,METH_VARARGS,nullptr};
        static PyMethodDef live={"call_view",callHost<true>,METH_VARARGS,nullptr};
        static PyMethodDef accessDef={"_access",accessHost,METH_VARARGS,nullptr};
        static PyType_Slot slots[]={
            {Py_tp_iter,reinterpret_cast<void*>(PyObject_SelfIter)},
            {Py_tp_iternext,reinterpret_cast<void*>(nextItem)},
            {Py_tp_traverse,reinterpret_cast<void*>(visitCursor)},
            {Py_tp_clear,reinterpret_cast<void*>(clearCursor)},
            {Py_tp_dealloc,reinterpret_cast<void*>(dropCursor)},
            {0,nullptr}
        };
        PyType_Spec specCursor={"rutis.ListIterator",sizeof(Cursor),0,
            Py_TPFLAGS_DEFAULT|Py_TPFLAGS_HAVE_GC|Py_TPFLAGS_DISALLOW_INSTANTIATION,slots};
        cursor=PyType_FromSpec(&specCursor);
        if (!cursor) fail();
        static PyMethodDef fast={"_iterate",iterate,METH_O,nullptr};
        static PyMethodDef alloc={"buffer",allocate,METH_O,nullptr};
        values.type=exporterType();
        if (!values.type) fail();
        values.globals=globals=PyDict_New();
        auto me=checked(PyCapsule_New(this,"rutis",nullptr));
        auto call=checked(PyCFunction_New(&def,me.get()));
        auto buffer=checked(PyCFunction_New(&alloc,me.get()));
        auto callView=checked(PyCFunction_New(&live,me.get()));
        auto fastFn=checked(PyCFunction_New(&fast,me.get()));
        auto getter=checked(PyCFunction_New(&accessDef,me.get()));
        if (!globals || PyDict_SetItemString(globals,"call",call.get())<0 ||
            PyDict_SetItemString(globals,"call_view",callView.get())<0 ||
            PyDict_SetItemString(globals,"_iterate",fastFn.get())<0 ||
            PyDict_SetItemString(globals,"_access",getter.get())<0 ||
            PyDict_SetItemString(globals,"buffer",buffer.get())<0) fail();
        Ref code(PyRun_String(R"PY(
import importlib, sys, types, inspect
from pathlib import Path
import weakref
from collections.abc import MutableMapping, MutableSequence, Sequence
_cache=weakref.WeakValueDictionary()
_find=_cache.get
class _Export:
    def __init__(self,value):
        self.value=value
class _View:
    __slots__=('_cap','__weakref__')
    def __init__(self,cap):
        self._cap=cap
    def __len__(self):
        return _access(self._cap,'len',None,None)
class _Text(_View,Sequence):
    __slots__=('_size',)
    def __init__(self,cap,size):
        super().__init__(cap)
        self._size=size
    def __len__(self): return self._size
    def __getitem__(self,index):
        if isinstance(index,slice):
            start,stop,step=index.indices(self._size)
            if step!=1: return str(self)[index]
            return _access(self._cap,'slice',start,stop)
        if not isinstance(index,int): raise TypeError('expected integer index')
        if index<0: index+=self._size
        if not 0<=index<self._size: raise IndexError(index)
        return _access(self._cap,'slice',index,index+1)
    def __str__(self): return self[:]
    def __repr__(self): return repr(str(self))
    def __eq__(self,other):
        if isinstance(other,_Text): other=str(other)
        return str(self)==other
    def __hash__(self): return hash(str(self))
    def __contains__(self,other): return other in str(self)
    def __getattr__(self,name): return getattr(str(self),name)
class _Map(_View,MutableMapping):
    __slots__=()
    def __iter__(self):
        return iter(_access(self._cap,'keys',None,None))
    def __contains__(self,key):
        return isinstance(key,str) and _access(self._cap,'has',key,None)
    def __getitem__(self,key):
        if not isinstance(key,str): raise KeyError(key)
        try: return _access(self._cap,'get',key,None)
        except RuntimeError as exc:
            if str(exc)=='missing graph key': raise KeyError(key) from None
            raise
    def __setitem__(self,key,value):
        if not isinstance(key,str): raise TypeError('expected string key')
        _access(self._cap,'set',key,value)
    def __delitem__(self,key):
        if key not in self: raise KeyError(key)
        _access(self._cap,'del',key,None)
class _List(_View,MutableSequence):
    __slots__=()
    def __iter__(self): return _iterate(self)
    def _index(self,i):
        if not isinstance(i,int): raise TypeError('expected integer index')
        if i<0: i+=len(self)
        if i<0: raise IndexError(i)
        return i
    def __getitem__(self,i):
        if isinstance(i,slice): return [self[j] for j in range(*i.indices(len(self)))]
        try: return _access(self._cap,'get',i if type(i) is int and i>=0 else self._index(i),None)
        except RuntimeError as exc:
            if str(exc)=='missing graph key': raise IndexError(i) from None
            raise
    def __setitem__(self,i,value):
        i=self._index(i)
        if i>=len(self): raise IndexError(i)
        _access(self._cap,'set',i,value)
    def __delitem__(self,i):
        i=self._index(i)
        if i>=len(self): raise IndexError(i)
        _access(self._cap,'del',i,None)
    def insert(self,i,value):
        n=len(self)
        i=max(n+i,0) if i<0 else min(i,n)
        _access(self._cap,'insert',i,value)
def _wrap(ident,array,cap):
    proxy=(_List if array else _Map)(cap)
    _cache[ident]=proxy
    return proxy
def _operate(obj,op,key,value):
    array=type(obj) is list
    if op=='len': return len(obj)
    if array:
        if op=='page':
            out=[]
            for i in range(key,min(key+1024,len(obj))):
                x=obj[i]
                if type(x) not in (bool,int,float) and x is not None: break
                if type(x) is int and not -(1<<63)<=x<(1<<64): break
                if type(x) is float and not -float('inf')<x<float('inf'): break
                out.append(x)
            return out
        if op=='push': obj.extend(value); return len(obj)
        if op=='unshift': obj[:0]=value; return len(obj)
        if op=='pop': return obj.pop()
        if op=='shift': return obj.pop(0)
    if op=='keys':
        if not all(type(k) is str for k in obj): raise TypeError('expected string key')
        return list(obj)
    if array:
        if type(key) is not int or key<0: raise TypeError('expected integer index')
        exists=key<len(obj)
    else:
        if type(key) is not str: raise TypeError('expected string key')
        exists=key in obj
    if op=='has': return exists
    if op=='set':
        if array and key==len(obj): obj.append(value)
        else: obj[key]=value
        return
    if not exists: raise RuntimeError('missing graph key')
    if op=='add':
        if type(value) is not int or type(obj[key]) is not int:
            raise TypeError('expected safe integers')
        x=obj[key]+value
        if max(abs(obj[key]),abs(value),abs(x))>=2**53: raise OverflowError('expected safe integers')
        obj[key]=x
        return x
    if op=='get': return obj[key]
    if op=='del': del obj[key]; return
    raise ValueError('unknown graph operation')
_exports={}
_entries=set()
def _retire():
    import gc
    _exports.clear()
    for name in _entries:
        sys.modules.pop(name,None)
    _entries.clear()
    gc.collect()
def atomic_add(obj,key,delta=1):
    if type(obj) in (_Map,_List):
        return _access(obj._cap,'add',key,delta)
    if type(obj) not in (dict,list): raise TypeError('expected live container')
    return _operate(obj,'add',key,delta)
def call_many(service, method, rows):
    return call(service,'__rutis_many',method,rows)
def _run(fn,args):
    result=fn(*args)
    if inspect.isawaitable(result):
        import asyncio
        return asyncio.run(result)
    return result
def _load(alias,module,root):
    root=Path(root).resolve()
    if not _exports:
        sys.path.insert(0,str(root))
        bridge=types.ModuleType('rutis')
        bridge.call=call
        bridge.call_view=call_view
        bridge.view=_Export
        bridge.call_many=call_many
        bridge.atomic_add=atomic_add
        bridge.buffer=buffer
        sys.modules['rutis']=bridge
    mod=importlib.import_module(module)
    if not getattr(mod,'__file__',None) or not Path(mod.__file__).resolve().is_relative_to(root):
        raise ImportError('package entry outside root: '+module)
    methods={k:v for k,v in vars(mod).items() if not k.startswith('_') and inspect.isroutine(v)}
    _exports[alias]=methods
    _entries.add(module)
    return {k:'sync' for k in methods}
def _invoke(alias,name,args):
    methods=_exports[alias]
    if name=='__rutis_many':
        target,rows=args
        fn=methods[target]
        return [_run(fn,row) for row in rows]
    return _run(methods[name],args)
)PY",Py_file_input,globals,globals));
        if (!code) fail();
        return run("_load",spec.alias,spec.module,spec.root);
    }
    Value invoke(const std::string& alias,const std::string& method,const Value& args) override {
        Attached hold(child);
        return run("_invoke",alias,method,args);
    }
};
}
void initialize_python(){static Main main;}
std::unique_ptr<Engine> python(){return std::make_unique<Python>();}
}
