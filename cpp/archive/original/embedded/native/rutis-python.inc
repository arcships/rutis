/* Included in CPython's GIL build. Trial counts live in a side table:
 * no GC list edits, temporary INCREFs, callbacks into Python or weak clearing.
 * The owner invalidates the cursor before mutator entry or unpin. At each
 * resume also reject a changed thread set, even a thread that already exited.
 * Disposing an invalidated cursor never dereferences a borrowed pointer. */
/* Zero is the null link. Once the incoming count has been tested the
 * same word stores a live flag and the next worklist index. */
#define RUTIS_LIVE UINT32_C(0x80000000)
#define RUTIS_BLOCK 512
typedef struct {
    PyObject *obj;
    uint32_t chain, state;
} RutisCell;
typedef struct {
    RutisCell cells[RUTIS_BLOCK];
    uint32_t buckets[RUTIS_BLOCK];
} RutisBlock;

/* The detached vector still owns each reference. The deallocator takes
 * this path only after the exact list is dead and has been untracked.
 * Items that may contain bridges are dropped before resuming the mutator.
 * Never defer a finalizable subclass or an arbitrary Python object. */
typedef struct RutisBatch {
    PyListObject *owner;
    PyObject **array;
    Py_ssize_t count;
    Py_ssize_t urgent[256];
    size_t used;
    int taken, repeat;
    struct RutisBatch *next;
} RutisBatch;

static __declspec(thread) RutisBatch *rutis_armed;

static inline int
rutis_scalar(PyObject *o)
{
    return o && (Py_IsNone(o) || PyLong_CheckExact(o) || PyBool_Check(o) ||
        PyFloat_CheckExact(o) || PyBytes_CheckExact(o) || PyUnicode_CheckExact(o));
}

/* A private leaf with no bridge or outgoing GC edges contributes nothing
 * to trial deletion. Repeated/aliased containers still take the table path. */
static int
rutis_leaf(PyObject *o)
{
    if (rutis_scalar(o)) return 1;
    if (!o || Py_REFCNT(o) != 1) return 0;
    if (PySet_CheckExact(o)) return PySet_GET_SIZE(o) == 0;
    if (PyDict_CheckExact(o)) {
        PyDictObject *mp=(PyDictObject *)o;
        PyDictKeysObject *keys=mp->ma_keys;
        if (_PyDict_HasSplitTable(mp) || keys->dk_nentries>8) return 0;
        for (Py_ssize_t i=0; i<keys->dk_nentries; ++i) {
            PyObject *k,*v;
            if (DK_IS_UNICODE(keys)) {
                k=DK_UNICODE_ENTRIES(keys)[i].me_key;
                v=DK_UNICODE_ENTRIES(keys)[i].me_value;
            } else {
                k=DK_ENTRIES(keys)[i].me_key;
                v=DK_ENTRIES(keys)[i].me_value;
            }
            if (v && (!rutis_scalar(k) || !rutis_scalar(v))) return 0;
        }
        return 1;
    }
    int list = PyList_CheckExact(o);
    if (!list && !PyTuple_CheckExact(o)) return 0;
    Py_ssize_t n = list ? PyList_GET_SIZE(o) : PyTuple_GET_SIZE(o);
    if (n > 8) return 0;
    for (Py_ssize_t i=0; i<n; ++i)
        if (!rutis_scalar(list ? PyList_GET_ITEM(o,i) : PyTuple_GET_ITEM(o,i))) return 0;
    return 1;
}

/* Only the Rutis owner opts into paging automatic generation-2 work.
 * A page is an ordinary younger collection with old objects appended.
 * References from outside it are external roots in deduce_unreachable.
 * Never suspend with flags set or hold a GC-list cursor across a callback.
 * A cycle spanning pages can wait until the next full collection. */
static __declspec(thread) GCState *rutis_gc;
static __declspec(thread) unsigned rutis_pages, rutis_grace;
static __declspec(thread) size_t rutis_scanned;

__declspec(dllexport) size_t
rutis_python_pages_v3(int enable)
{
    size_t result=rutis_scanned;
    rutis_scanned=0;
    if (enable>=0) {
        rutis_gc=enable ? &_PyThreadState_GET()->interp->gc : NULL;
        rutis_grace=rutis_pages=0;
    }
    return result;
}

static int
rutis_auto_page(GCState *gc)
{
    if (rutis_gc!=gc || gc->debug || rutis_pages>=1024 ||
        gc->long_lived_pending+gc->long_lived_total < 32768 ||
        !gc_list_is_empty(&gc->permanent_generation.head)) return 0;
    PyGC_Head *head=GEN_HEAD(gc,0);
    PyGC_Head *p=GC_NEXT(head);
    int leaves=0;
    for (int i=0; i<128 && p!=head; i++,p=GC_NEXT(p))
        leaves+=rutis_leaf(FROM_GC(p));
    if (leaves>=96) rutis_grace=64;
    return rutis_grace>0;
}

static Py_ssize_t
rutis_rotate_old(PyGC_Head *old, PyGC_Head *young)
{
    Py_ssize_t moved=0;
    PyGC_Head *last=GC_PREV(old);
    for (int i=0; i<4096 && GC_NEXT(old)!=old; ++i) {
        PyGC_Head *p=GC_NEXT(old);
        PyObject *v=FROM_GC(p);
        if (PyList_CheckExact(v) && PyList_GET_SIZE(v)>8192)
            gc_list_move(p,old);
        else {
            gc_list_move(p,young);
            ++moved;
        }
        if (p==last) break;
    }
    ++rutis_pages;
    ++rutis_scanned;
    --rutis_grace;
    return moved;
}

/* Recognize closed components below a list edge. Count *every* local
 * owner, including repeated edges, back edges and the vector slot. No
 * user traversal, descriptor, tracked extension or finalizer is allowed.
 * Large/open components fall through to normal trial tracing. */
#define RUTIS_COMPONENT 32
typedef struct {
    PyObject *items[RUTIS_COMPONENT];
    unsigned refs[RUTIS_COMPONENT];
    unsigned size, work;
    int duplicate;
} RutisComponent;

static int
rutis_child(RutisComponent *c, PyObject *o)
{
    if (!o || ++c->work>128) return 0;
    if (rutis_scalar(o)) return 1;
    if (!PyList_CheckExact(o) && !PyTuple_CheckExact(o) && !PyDict_CheckExact(o))
        return 0;
    unsigned i=0;
    while (i<c->size && c->items[i]!=o) ++i;
    if (i==c->size) {
        if (i==RUTIS_COMPONENT) return 0;
        c->items[i]=o;
        c->refs[i]=1;
        ++c->size;
    } else {
        ++c->refs[i];
        c->duplicate=1;
    }
    return 1;
}

static int
rutis_component(RutisComponent *c, PyObject *root)
{
    if (!rutis_child(c,root)) return 0;
    for (unsigned i=0; i<c->size; ++i) {
        PyObject *o=c->items[i];
        if (PyDict_CheckExact(o)) {
            PyDictObject *mp=(PyDictObject *)o;
            PyDictKeysObject *keys=mp->ma_keys;
            if (_PyDict_HasSplitTable(mp) || keys->dk_nentries>64 ||
                (mp->_ma_watcher_tag & DICT_WATCHER_MASK)) return 0;
            Py_ssize_t pos=0;
            PyObject *k,*v;
            while (PyDict_Next(o,&pos,&k,&v))
                if (!rutis_scalar(k) || !rutis_child(c,v)) return 0;
        } else {
            int list=PyList_CheckExact(o);
            Py_ssize_t n=list ? PyList_GET_SIZE(o) : PyTuple_GET_SIZE(o);
            if (n>128) return 0;
            for (Py_ssize_t j=0;j<n;++j)
                if (!rutis_child(c,list ? PyList_GET_ITEM(o,j) : PyTuple_GET_ITEM(o,j)))
                    return 0;
        }
    }
    for (unsigned i=0;i<c->size;++i)
        if (Py_REFCNT(c->items[i])!=c->refs[i]) return 0;
    return c->size!=0;
}

static __declspec(thread) size_t rutis_components,rutis_links,rutis_spent;
static __declspec(thread) int rutis_disposing;

__declspec(dllexport) void
rutis_python_counts_v4(size_t *components, size_t *links, size_t *spent)
{
    *components=rutis_components;
    *links=rutis_links;
    *spent=rutis_spent;
    rutis_components=rutis_links=rutis_spent=0;
}

/* Called from weakrefobject.c after the target and callback have been
 * cleared, while the callback tuple still owns the exact ref. Its only
 * tp_traverse edge is wr_callback and a spent ref cannot be retargeted.
 * Never change GC lists during cyclic GC, freeze, or in another interpreter. */
void
_PyRutisSpentRef(PyObject *ref)
{
    if (!rutis_disposing || !rutis_gc || !PyWeakref_CheckRefExact(ref) ||
        ((PyWeakReference *)ref)->wr_callback ||
        ((PyWeakReference *)ref)->wr_object!=Py_None ||
        rutis_gc!=&_PyThreadState_GET()->interp->gc ||
        _Py_atomic_load_int(&rutis_gc->collecting) ||
        !gc_list_is_empty(&rutis_gc->permanent_generation.head) ||
        !PyObject_GC_IsTracked(ref)) return;
    PyObject_GC_UnTrack(ref);
    ++rutis_spent;
}

static unsigned
rutis_drop_component(PyObject *v)
{
    if (rutis_leaf(v)) return 1;
    RutisComponent c;
    c.size=c.work=0;
    c.duplicate=0;
    /* Check again, under this interpreter's GIL, immediately before
     * breaking links. Any newly acquired strong root vetoes the clear. */
    if (rutis_component(&c,v)) {
        ++rutis_components;
        if (c.duplicate) {
            ++rutis_links;
            for (unsigned i=0;i<c.size;++i) Py_INCREF(c.items[i]);
            for (unsigned i=0;i<c.size;++i) {
                PyObject *o=c.items[i];
                if (PyList_CheckExact(o)) PyList_Clear(o);
                else if (PyDict_CheckExact(o)) PyDict_Clear(o);
            }
            for (unsigned i=0;i<c.size;++i) Py_DECREF(c.items[i]);
        }
    }
    return 1+c.work;
}

int
_PyRutisDetachList(PyListObject *list)
{
    for (RutisBatch *b=rutis_armed; b; b=b->next) {
        if (b->taken || b->owner != list || b->array != list->ob_item ||
            b->count != Py_SIZE(list)) continue;
        b->taken = 1;
        list->ob_item = NULL;
        Py_SET_SIZE(list,0);
        list->allocated=0;
        while (b->used) {
            Py_ssize_t i=b->urgent[--b->used];
            Py_CLEAR(b->array[i]);
        }
        return 1;
    }
    return 0;
}

__declspec(dllexport) void
rutis_python_arm_v3(void *plan)
{
    rutis_armed=plan;
}

/* Called without touching borrowed list addresses after any invalidation.
 * Return true only if all planned lists actually died and no back-edge
 * or duplicate required a normal cyclic collection. */
__declspec(dllexport) int
rutis_python_commit_v3(void **plan, void **pending)
{
    rutis_armed=NULL;
    RutisBatch *b=*plan;
    *plan=NULL;
    int simple=b!=NULL;
    while (b) {
        RutisBatch *next=b->next;
        if (b->repeat || !b->taken) simple=0;
        if (b->taken) {
            b->next=*pending;
            *pending=b;
        } else PyMem_RawFree(b);
        b=next;
    }
    return simple;
}

__declspec(dllexport) int
rutis_python_release_v3(void **queue, size_t budget, size_t *weak)
{
    *weak=0;
    while (*queue && budget) {
        RutisBatch *b=*queue;
        PyObject *v=b->array[--b->count];
        b->array[b->count]=NULL;
        /* Empty sets are weak-referenceable. Normal tp_dealloc clears
         * the weakrefs and invokes callbacks. Stop at a small batch. */
        if (v && PySet_CheckExact(v)) ++*weak;
        unsigned cost=v ? rutis_drop_component(v) : 1;
        ++rutis_disposing;
        Py_XDECREF(v);
        --rutis_disposing;
        budget=cost<budget ? budget-cost : 0;
        if (!b->count) {
            *queue=b->next;
            PyMem_Free(b->array);
            PyMem_RawFree(b);
        }
        if (*weak >= 128) break;
    }
    return *queue==NULL;
}

typedef struct {
    RutisBlock **blocks;
    size_t capacity, used, size, buckets, base;
    Py_ssize_t index;
    uint32_t cursor,live,last;
    RutisBatch *plan,*current;
    int repeat, plans;
    uint64_t edges[64];
    int phase;
    size_t remaining, peak;
    visitproc record;
    void *context;
} RutisMark;

// No object in these blocks is owned by the marker. After cancellation
// even a freed or re-used address is safe: only the raw pages are touched.
__declspec(dllexport) int
rutis_python_discard_v3(void **slot)
{
    RutisMark *s=*slot;
    if (!s) return 1;
    size_t limit=64;
    while (s->used && limit--) PyMem_RawFree(s->blocks[--s->used]);
    if (s->used) return 0;
    while (s->plan) {
        RutisBatch *b=s->plan;
        s->plan=b->next;
        PyMem_RawFree(b);
    }
    PyMem_RawFree(s->blocks);
    PyMem_RawFree(s);
    *slot=NULL;
    return 1;
}

__declspec(dllexport) uint64_t
rutis_python_epoch_v2(void)
{
    PyThreadState *ts = _PyThreadState_GET();
    PyInterpreterState *interp = ts->interp;
    uint64_t generation = 0;
    HEAD_LOCK(interp->runtime);
    if (interp->threads.head == ts && !ts->next) {
        generation = interp->threads.next_unique_id;
    }
    HEAD_UNLOCK(interp->runtime);
    return generation;
}

static RutisCell *
rutis_cell(RutisMark *s, uint32_t id)
{
    size_t i = (size_t)id-1;
    return &s->blocks[i/RUTIS_BLOCK]->cells[i%RUTIS_BLOCK];
}

static uint32_t *
rutis_bucket(RutisMark *s, size_t i)
{
    return &s->blocks[i/RUTIS_BLOCK]->buckets[i%RUTIS_BLOCK];
}

static size_t
rutis_hash(PyObject *o)
{
    size_t x = (size_t)o >> 4;
    return (x ^ (x >> 13)) * (size_t)2654435761u;
}

static uint32_t *
rutis_find(RutisMark *s, PyObject *o)
{
    size_t slot = rutis_hash(o) & (2 * s->base - 1);
    if (slot >= s->buckets) slot -= s->base;
    uint32_t *link = rutis_bucket(s, slot);
    while (*link && rutis_cell(s,*link)->obj != o) link = &rutis_cell(s,*link)->chain;
    return link;
}

static int
rutis_block(RutisMark *s)
{
    if (s->used == s->capacity) {
        size_t n = s->capacity ? 2 * s->capacity : 8;
        if (n <= s->capacity || n > SIZE_MAX / sizeof(RutisBlock *)) return -1;
        void *p = PyMem_RawRealloc(s->blocks, n * sizeof(RutisBlock *));
        if (!p) return -1;
        s->capacity = n;
        s->blocks = p;
    }
    RutisBlock *b = PyMem_RawCalloc(1, sizeof(RutisBlock));
    if (!b) return -1;
    s->blocks[s->used++] = b;
    return 0;
}

static void
rutis_live(RutisMark *s, uint32_t id)
{
    RutisCell *p=rutis_cell(s,id);
    if (p->state & RUTIS_LIVE) return;
    p->state=RUTIS_LIVE;
    if (s->last) rutis_cell(s,s->last)->state |= id;
    else s->live=id;
    s->last=id;
}

static int
rutis_edge(PyObject *o, void *data)
{
    RutisMark *s = data;
    if (s->remaining) --s->remaining;
    if (s->phase == 4) {
        if (s->repeat && s->size<=64 && PyObject_GC_IsTracked(o)) {
            uint32_t child=*rutis_find(s,o);
            if (child && !(rutis_cell(s,child)->state & RUTIS_LIVE))
                s->edges[s->cursor-1] |= UINT64_C(1) << (child-1);
        }
        return s->record(o,s->context);
    }
    if (!PyObject_GC_IsTracked(o) || _Py_IsImmortal(o) ||
        PyType_Check(o) || PyModule_Check(o) || PyCode_Check(o) ||
        PyFrame_Check(o) || PyWeakref_Check(o) ||
        Py_TYPE(o)->tp_del || Py_TYPE(o)->tp_finalize)
        return s->phase == 0 ? -1 : 0;
    uint32_t *link = rutis_find(s, o);
    if (s->phase == 3) {
        if (!*link) return -1;
        rutis_live(s, *link);
        return 0;
    }
    if (!*link) {
        if (s->size >= RUTIS_LIVE-1) return -1;
        if (s->size / RUTIS_BLOCK == s->used && rutis_block(s)) return -1;
        uint32_t id=(uint32_t)++s->size;
        *link=id;
        RutisCell *p=rutis_cell(s,id);
        p->obj=o;
        p->state=1;
        /* Split one chain per insertion, never rehash the whole graph. */
        if (s->size > s->buckets) {
            uint32_t *left=rutis_bucket(s,s->buckets-s->base);
            uint32_t *right=rutis_bucket(s,s->buckets++);
            while (*left) {
                uint32_t item=*left;
                RutisCell *cell=rutis_cell(s,item);
                if (rutis_hash(cell->obj) & s->base) {
                    *left=cell->chain;
                    cell->chain=*right;
                    *right=item;
                } else left=&cell->chain;
            }
            if (s->buckets==2*s->base) s->base*=2;
        }
    } else {
        if (!s->phase) return -1;
        s->repeat=1;
        if (++rutis_cell(s,*link)->state >= RUTIS_LIVE) return -1;
    }
    return 0;
}

/* Built-in containers can be much larger than a slice. Match their strong
 * edges, charging even empty dict/set slots. Extension tp_traverse is atomic. */
static int
rutis_walk(RutisMark *s, PyObject *o)
{
    if (PyList_CheckExact(o) || PyTuple_CheckExact(o)) {
        int list = PyList_CheckExact(o);
        Py_ssize_t n = list ? PyList_GET_SIZE(o) : PyTuple_GET_SIZE(o);
        if (!s->index && list && s->phase==4 && n>=4096 && s->plans<32) {
            RutisBatch *b=PyMem_RawCalloc(1,sizeof(RutisBatch));
            if (b) {
                b->next=s->plan;
                b->owner=(PyListObject *)o;
                b->array=b->owner->ob_item;
                b->count=n;
                b->repeat=s->repeat;
                s->current=s->plan=b;
                ++s->plans;
            }
        }
        while (s->index < n) {
            if (!s->remaining) return 1;
            Py_ssize_t i = s->index++;
            PyObject *v = list ? PyList_GET_ITEM(o,i) : PyTuple_GET_ITEM(o,i);
            if (rutis_leaf(v)) {--s->remaining;continue;}
            RutisComponent component;
            component.size=component.work=0;
            component.duplicate=0;
            int private_part=rutis_component(&component,v);
            s->remaining=component.work<s->remaining ? s->remaining-component.work : 0;
            if (private_part) continue;
            if (s->current) {
                RutisBatch *b=s->current;
                if (b->used==256) {
                    s->plan=b->next;
                    s->current=NULL;
                    PyMem_RawFree(b);
                } else b->urgent[b->used++]=i;
            }
            if (!v || rutis_edge(v,s)) return -1;
        }
    } else if (PyDict_CheckExact(o)) {
        PyDictObject *mp = (PyDictObject *)o;
        PyDictKeysObject *keys = mp->ma_keys;
        while (s->index < keys->dk_nentries) {
            if (!s->remaining) return 1;
            Py_ssize_t i = s->index++;
            PyObject *k = NULL, *v;
            if (DK_IS_UNICODE(keys)) {
                v = _PyDict_HasSplitTable(mp) ? mp->ma_values->values[i] :
                    DK_UNICODE_ENTRIES(keys)[i].me_value;
            } else {
                PyDictKeyEntry *e = &DK_ENTRIES(keys)[i];
                k = e->me_key;
                v = e->me_value;
            }
            if (!v) { --s->remaining; continue; }
            if (rutis_edge(v,s) || (k && rutis_edge(k,s))) return -1;
        }
    } else if (PyAnySet_CheckExact(o)) {
        PySetObject *set = (PySetObject *)o;
        while (s->index <= set->mask) {
            if (!s->remaining) return 1;
            setentry *e = &set->table[s->index++];
            if (!e->key || e->hash == -1) { --s->remaining; continue; }
            if (rutis_edge(e->key,s)) return -1;
        }
    } else if (Py_TYPE(o)->tp_traverse(o,rutis_edge,s)) return -1;
    s->current=NULL;
    s->index = 0;
    return 0;
}

__declspec(dllexport) int
rutis_python_step_v3(void **slot, PyObject *const *roots, Py_ssize_t count,
                     visitproc record, void *context, size_t budget, uint64_t epoch, void **plan, size_t *bytes)
{
    RutisMark *s = *slot;
    int result = -1;
    if (!budget || !epoch || !roots || count <= 0 || !record ||
        epoch != rutis_python_epoch_v2()) goto dispose;
    GCState *gc = &_PyThreadState_GET()->interp->gc;
    int expected = 0;
    if (!gc_list_is_empty(&gc->permanent_generation.head) ||
        !_Py_atomic_compare_exchange_int(&gc->collecting,&expected,1)) goto dispose;
    if (!s) {
        *slot = s = PyMem_RawCalloc(1,sizeof(RutisMark));
        if (!s || rutis_block(s)) goto done;
        s->base = s->buckets = RUTIS_BLOCK;
    }
    if (s->phase==5) {result=1;goto done;}
    s->remaining = budget;
    s->record = record;
    s->context = context;
    while (s->remaining) {
        if (!s->phase) {
            if (s->index < count) {
                if (rutis_edge(roots[s->index++],s)) goto done;
                continue;
            }
            s->index = 0;
            s->phase = 1;
            s->cursor = 1;
        }
        uint32_t id=s->phase==3 ? s->live : s->cursor;
        if (!id || id>s->size) {
            if (++s->phase == 5) {
                /* Multiple roots or a shared child can repeat without a
                 * cycle. Peel sinks in the small remaining dead graph.
                 * The graph was built by the sliced confirmation pass.
                 * A cycle or a larger graph retains the normal fallback. */
                if (s->plan && s->repeat && s->size<=64) {
                    uint64_t left=UINT64_MAX;
                    for (;;) {
                        uint64_t next=0;
                        for (size_t i=0; i<s->size; ++i)
                            if (s->edges[i] & left) next |= UINT64_C(1) << i;
                        if (!next || next==left) {
                            if (!next)
                                for (RutisBatch *b=s->plan;b;b=b->next) b->repeat=0;
                            break;
                        }
                        left=next;
                    }
                }
                result=1;
                goto done;
            }
            s->cursor=1;
            continue;
        }
        RutisCell *p=rutis_cell(s,id);
        if (s->phase==2) {
            Py_ssize_t refs=Py_REFCNT(p->obj);
            if (refs<p->state) goto done;
            if (refs>p->state) rutis_live(s,id);
        } else if (s->phase != 4 || !(p->state & RUTIS_LIVE)) {
            int status = rutis_walk(s,p->obj);
            if (status < 0) goto done;
            if (status > 0) break;
        }
        if (s->phase == 3) {
            s->live = p->state & ~RUTIS_LIVE;
            if (!s->live) s->last = 0;
        } else ++s->cursor;
        if (s->remaining) --s->remaining;
    }
    result = 0;
done:
    _Py_atomic_store_int(&gc->collecting,0);
    if (s && bytes) {
        size_t allocated=s->used*sizeof(RutisBlock)+s->capacity*sizeof(void *)+sizeof(*s);
        if (allocated>s->peak) s->peak=allocated;
        *bytes=s->peak;
    }
    if (!result) return 0;
    if (result==1 && s->used>64) {
        rutis_python_discard_v3(slot);
        return 0;
    }
dispose:
    if (s) {
        if (plan && result==1) {
            *plan=s->plan;
            s->plan=NULL;
        }
        // Keep the v2 synchronous cancellation contract for other embedders.
        while (!rutis_python_discard_v3(slot)) {}
    }
    return result;
}
__declspec(dllexport) int
rutis_python_step_v2(void **slot, PyObject *const *roots, Py_ssize_t count,
                     visitproc record, void *context, size_t budget, uint64_t epoch)
{
    return rutis_python_step_v3(slot,roots,count,record,context,budget,epoch,NULL,NULL);
}
#undef RUTIS_COMPONENT
#undef RUTIS_BLOCK
#undef RUTIS_LIVE
