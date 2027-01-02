// Runs after overload resolution and template instantiation. FTLC has already
// lowered references and indirect struct returns to explicit storage arguments.
namespace Ftl::RutisFlow {
using E=ExprKind;
using S=StmtKind;
using K=TypeKind;
namespace rule=::rutis_checked;
struct Place {
    Var* root=nullptr;
    unsigned frame=0;
    u64 lo=0,hi=0;
    bool same(const Place& other) const {
        return root && root==other.root && frame==other.frame;
    }
    bool contains(const Place& p) const {
        return same(p) && rule::covers(lo,hi,p.lo,p.hi);
    }
    bool intersects(const Place& p) const {
        return same(p) && rule::overlap(lo,hi,p.lo,p.hi);
    }
};
struct Value {
    Place at;
    unsigned tag=0;
    unsigned depth=0;
};
struct Flow {
    Vec<Place> moved;
    Vec<Value> types;
    Vec<Value> borrows;
    unsigned depth(Place p) const {
        unsigned result=0;
        for (auto& b:borrows)
            if (b.at.intersects(p) && result<b.depth) result=b.depth;
        return result;
    }
    void borrow(Place p,unsigned lifetime) {
        if (!p.root || !lifetime) return;
        for (auto& b:borrows) if (b.at.contains(p) && p.contains(b.at)) {
            if (b.depth<lifetime) b.depth=lifetime;
            return;
        }
        borrows.push_back({p,0,lifetime});
    }
    void read(Place p,SrcLoc where) const {
        for (const auto& m:moved) if (m.intersects(p))
            fatal(where,"rutis: use of moved field in '{}' at byte {}",interner().name(p.root->name),p.lo);
    }
    unsigned type(Place p) const {
        for (const auto& v:types) if (v.at.contains(p) && p.contains(v.at)) return v.tag;
        return 0;
    }
    void write(Place p,unsigned tag) {
        if (!p.root) return;
        for (usize i=borrows.size();i>0;--i)
            if (p.contains(borrows[i-1].at)) borrows.erase(borrows.begin()+i-1);
        for (usize i=moved.size();i>0;--i)
            if (p.contains(moved[i-1])) moved.erase(moved.begin()+i-1);
        for (usize i=types.size();i>0;--i)
            if (p.intersects(types[i-1].at)) types.erase(types.begin()+i-1);
        if (tag) types.push_back({p,tag});
    }
    void join(const Flow& other) {
        for (auto b:other.borrows) borrow(b.at,b.depth);
        for (auto p:other.moved) {
            bool known=false;
            for (auto q:moved) if (q.contains(p)) known=true;
            if (!known) moved.push_back(p);
        }
        for (usize i=types.size();i>0;--i)
            if (other.type(types[i-1].at)!=types[i-1].tag) types.erase(types.begin()+i-1);
    }
};
struct Binding {Var* var; Value value;};
static bool indirect(Type* t) {return t && (t->kind==K::Ref || t->kind==K::Ptr);}
static bool module(StringView name) {return name.starts_with("rutis::Module::");}
static bool user(Func* f) {
    return f && f->body && !f->runtime && !f->body_errors && !module(interner().name(f->name));
}
static unsigned producer(StringView n) {
    if (n=="null") return 1;
    if (n=="boolean") return 2;
    if (n=="integer") return 3;
    if (n=="real") return 4;
    if (n=="string") return 5;
    if (n=="list") return 6;
    if (n=="object" || n=="graph" || n=="link") return 7;
    return 0;
}
static unsigned consumer(StringView n) {
    if (n=="truth") return 2;
    if (n=="number") return 3;
    if (n=="decimal") return 4;
    if (n=="text") return 5;
    if (n=="append" || n=="at") return 6;
    if (n=="put" || n=="get") return 7;
    return 0;
}

struct Frame {
    Func* fn;
    Frame* caller;
    unsigned level;
    Flow& state;
    Vec<Binding> bindings;
    Value result;
    bool returned=false;
    unsigned& budget;

    Value local(Var* v) {
        while (v->alias) v=v->alias;
        if (v->in_return_slot && !fn->params.empty()) v=fn->params[0];
        if (v->at_ptr) v=v->at_ptr;
        for (usize i=bindings.size();i>0;--i)
            if (bindings[i-1].var==v) {
                auto b=bindings[i-1].value;
                if (b.at.root) b.tag=state.type(b.at);
                return b;
            }
        auto t=v->ty;
        bool input=false;
        for (auto p:fn->params) if (p==v) input=true;
        auto owner=v->global || (input && indirect(t)) ? 0u : level;
        if (indirect(t) && t->base) t=t->base;
        Place place{v,owner,0,t && t->size ? u64(t->size) : 1};
        return {place,state.type(place)};
    }
    void output(Value value,SrcLoc loc) {
        if (rule::escapes(indirect(fn->ty->base),value.at.root && value.at.frame==level))
            fatal(loc,"rutis: borrowed result escapes local storage in '{}'",interner().name(fn->name));
        if (value.depth && rule::outlives(level-1,value.depth))
            fatal(loc,"rutis: aggregate result contains a local borrow");
        if (returned) {
            if (result.depth<value.depth) result.depth=value.depth;
            if (result.tag!=value.tag) result.tag=0;
            if (!result.at.contains(value.at) || !value.at.contains(result.at)) result.at={};
        } else result=value;
        returned=true;
    }
    Value invoke(Expr* e) {
        Func* target=e->fn;
        Vec<Value> args;
        const auto& actual=e->cargs();
        for (usize i=0;i<actual.size();++i) {
            bool ref=target && i<target->params.size() && indirect(target->params[i]->ty);
            args.push_back(expr(actual[i],ref));
        }
        if (!target) return {};
        StringView name=interner().name(target->name);
        bool sret=!target->params.empty() && interner().name(target->params[0]->name)=="__ret";
        Value out{};
        if (module(name)) {
            auto method=name.substr(StringView("rutis::Module::").size());
            auto required=consumer(method);
            usize arg=sret ? 2 : 1;
            if ((method=="append" || method=="put") && args.size()>arg && args[arg].tag==1)
                state.write(args[arg].at,required);
            else if (required && args.size()>arg && !rule::deferred(required,args[arg].tag))
                fatal(e->loc,"rutis: incompatible value kind for Module::{}",method);
            out.tag=producer(method);
        } else if (user(target)) {
            for (auto frame=this;frame;frame=frame->caller)
                if (frame->fn==target) {
                    if (indirect(target->ty->base))
                        fatal(e->loc,"rutis: recursive borrow requires an explicit value result");
                    for (auto param:target->params)
                        if (indirect(param->ty))
                            fatal(e->loc,"rutis: recursive reference effects are unsupported");
                    return {};
                }
            if (level>=64) fatal(e->loc,"rutis: call analysis depth exceeded");
            Frame child{target,this,level+1,state,{}, {},false,budget};
            for (usize i=0;i<args.size() && i<target->params.size();++i) {
                auto param=target->params[i];
                if (indirect(param->ty)) child.bindings.push_back({param,args[i]});
                else {
                    auto place=child.local(param).at;
                    state.write(place,args[i].tag);
                    state.borrow(place,args[i].depth);
                }
            }
            child.stmt(target->body);
            out=child.result;
            if (!indirect(target->ty->base)) out.at={};
            for (usize i=state.borrows.size();i>0;--i)
                if (state.borrows[i-1].at.frame==child.level) state.borrows.erase(state.borrows.begin()+i-1);
            for (usize i=state.moved.size();i>0;--i)
                if (state.moved[i-1].frame==child.level) state.moved.erase(state.moved.begin()+i-1);
            for (usize i=state.types.size();i>0;--i)
                if (state.types[i-1].at.frame==child.level) state.types.erase(state.types.begin()+i-1);
        }
        if (sret && !args.empty()) {
            if (!out.tag && !module(name)) out.tag=state.type(args[0].at);
            if (out.depth<state.depth(args[0].at)) out.depth=state.depth(args[0].at);
            state.write(args[0].at,out.tag);
            state.borrow(args[0].at,out.depth);
        }
        return out;
    }
    Value expr(Expr* e,bool address=false) {
        if (!e) return {};
        if (!budget--) fatal(e->loc,"rutis: call analysis budget exceeded");
        Value v{};
        switch(e->kind) {
        case E::Var: v=local(e->var);break;
        case E::Member:{
            v=expr(e->a,true);
            if (!v.at.root || !e->ty || e->ival<0 || !e->ty->size) return {};
            auto start=v.at.lo+u64(e->ival);
            if (start<v.at.lo || start+e->ty->size<start) fatal(e->loc,"rutis: field range overflow");
            v.at.lo=start;
            v.at.hi=start+e->ty->size;
            v.tag=state.type(v.at);
            break;
        }
        case E::AddrOf:return expr(e->a,true);
        case E::Deref:v=expr(e->a,true);break;
        case E::Cast:return expr(e->a,address);
        case E::Comma:expr(e->a);return expr(e->b,address);
        case E::Call:v=invoke(e);break;
        case E::Desig:return expr(e->a,address);
        case E::InitList:{
            for (auto item:e->cargs()) {
                auto child=expr(item);
                if (item && indirect(item->ty) && child.depth<child.at.frame)
                    child.depth=child.at.frame;
                if (v.depth<child.depth) v.depth=child.depth;
            }
            return v;
        }
        case E::Assign:{
            auto dest=expr(e->a,true);
            auto rhs=expr(e->b);
            if (e->a && e->a->kind==E::Var && indirect(e->a->var->ty)) {
                if (e->a->var->global && rhs.at.frame)
                    fatal(e->loc,"rutis: local borrow stored in global");
                bindings.push_back({e->a->var,rhs});
                return rhs;
            }
            if (e->a && indirect(e->a->ty) && rhs.depth<rhs.at.frame) rhs.depth=rhs.at.frame;
            if (dest.at.root && rule::outlives(dest.at.frame,rhs.depth))
                fatal(e->loc,"rutis: borrowed storage would outlive its owner");
            state.write(dest.at,rhs.tag);
            state.borrow(dest.at,rhs.depth);
            if (dest.at.root && interner().name(dest.at.root->name)=="__ret") output(rhs,e->loc);
            return {dest.at,rhs.tag,rhs.depth};
        }
        case E::Cond:{
            expr(e->a);
            auto before=state;
            auto yes=expr(e->b,address);
            auto branch=state;
            state=before;
            auto no=expr(e->c,address);
            state.join(branch);
            if (yes.tag!=no.tag) yes.tag=0;
            if (yes.depth<no.depth) yes.depth=no.depth;
            if (!yes.at.contains(no.at) || !no.at.contains(yes.at)) {
                if (no.at.frame==level) yes.at=no.at;
                else if (yes.at.frame!=level) yes.at={};
            }
            return yes;
        }
        case E::StmtExpr:stmt(e->stmt);return {};
        default:
            expr(e->a);expr(e->b);
            for (auto item:e->cargs()) expr(item);
            return {};
        }
        if (!address && v.at.root) {
            state.read(v.at,e->loc);
            if (e->ty && (indirect(e->ty) || e->ty->kind==K::Struct || e->ty->kind==K::Array)) {
                if (v.depth<state.depth(v.at)) v.depth=state.depth(v.at);
            } else v.depth=0;
            if (e->xvalue || e->moved) state.moved.push_back(v.at);
        }
        return v;
    }
    void stmt(Stmt* s) {
        if (!s) return;
        stmt(s->init);
        if (s->kind==S::Return) {
            if (s->expr) output(expr(s->expr),s->loc);
            return;
        }
        auto v=expr(s->expr);
        if (s->kind==S::Decl && s->var && s->expr && s->expr->kind!=E::Assign) {
            if (indirect(s->var->ty)) bindings.push_back({s->var,v});
            else state.write(local(s->var).at,v.tag);
        }
        if (s->kind==S::While || s->kind==S::For || s->kind==S::DoWhile) {
            auto before=state;
            auto count=bindings.size();
            // Include the back edge, including a second use after a move.
            for (int pass=0;pass<2;++pass) {
                stmt(s->body);
                expr(s->step_expr());
                expr(s->expr);
                bindings.resize(count);
                if (s->kind!=S::DoWhile) state.join(before);
            }
            return;
        }
        if (s->kind==S::If) {
            auto before=state;
            auto count=bindings.size();
            stmt(s->body);
            auto first=state;
            bindings.resize(count);
            state=before;
            stmt(s->else_stmt());
            bindings.resize(count);
            state.join(first);
            return;
        }
        stmt(s->body);
        expr(s->step_expr());
        for(auto item:s->clist()) stmt(item);
    }
};
static void check(Program& prog) {
    for (auto f:prog.funcs) {
        if (!user(f)) continue;
        Flow state;
        unsigned budget=1000000;
        Frame root{f,nullptr,1,state,{}, {},false,budget};
        root.stmt(f->body);
    }
}
}
