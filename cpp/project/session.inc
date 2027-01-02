// Called with the worker lock held. The driver frame keeps all ownership of
// the parser's input, type caches, program, IR and code generation options.
// A revision owns its typed body and literal suffix. The original declarations
// remain address-stable (other TUs and the type caches point to them).
struct Revision {
    Arena storage;
    Func* tree=nullptr;
    Vec<String> strings;
    ~Revision() {storage.clear_session();}
};
struct EditScope {
    usize tokens;
    Vec<String>& strings;
    usize first;
    IR::Module& mod;
    EditScope(Revision& revision, Vec<String>& pool, IR::Module& m)
        : tokens(project_parser->token_count()), strings(pool), first(pool.size()),mod(m) {
        project_storage=&revision.storage;
    }
    ~EditScope() {
        project_storage=nullptr;
        project_parser->trim_tokens(tokens);
        strings.resize(first);
        if (mod.strings.size()>first) mod.strings.resize(first);
        if (mod.string_used.size()>first) mod.string_used.resize(first);
    }
};
struct Session {
    Program& prog;
    IR::Module& mod;
    const IR::LowerOptions& lo;
    const Backend::CodegenOptions& co;
    ProjectFiles::Files accepted=ProjectFiles::current;
    UnorderedMap<Func*,Unique<Revision>> versions;
    void update() {
        using namespace ProjectFiles;
        String path;
        for (const auto& [file,text]:current) if (text!=accepted.at(file)) {
            if (!path.empty() || !file.starts_with("cpp/src/") || !file.ends_with(".cpp"))
                throw std::runtime_error("multi-file-or-header");
            path=file;
        }
        if (path.empty()) throw std::runtime_error("no-source");
        auto& before=accepted.at(path);
        const auto& after=current.at(path);
        usize l=0, r=before.size(), end=after.size();
        while (l<r && l<end && before[l]==after[l]) ++l;
        while (l<r && l<end && before[r-1]==after[end-1]) {--r;--end;}
        auto& ranges=spans.at(path);
        Span* hit=nullptr;
        for (auto& s:ranges)
            if (s.end && s.start<l && r<=s.end) {
                if (hit) throw std::runtime_error("ambiguous-body");
                hit=&s;
            }
        if (!hit) throw std::runtime_error("outside-body");
        auto& s=*hit;
        auto* fn=s.fn;
        if (!fn || !fn->lower_node || !fn->body || fn->link || fn->va || fn->is_ctor ||
            fn->constexpr_kind>=2 || fn->tmpl_inst || fn->inst_of || fn->ret_by_auto ||
            fn->always_inline || fn==prog.main)
            throw std::runtime_error("special-definition");
        auto* original=IR::LowerShared::node_of(fn).irf;
        if (!J::ids.contains(original)) throw std::runtime_error("not-indexed");
        auto id=J::ids.at(original);
        if (!J::live.at(id).native) throw std::runtime_error("not-bound");
        auto stop=s.end-r+end;
        StringView body=StringView(after).substr(s.start,stop-s.start+1);
        auto old=StringView(before).substr(s.start,s.end-s.start+1);
        if (body.size()>65536 || body.back()!='}') throw std::runtime_error("fragment-size");
        for (auto word:{"__LINE__","__FILE__","__COUNTER__","co_await","co_yield","co_return",
                         "constexpr ","[](","[&","[="})
            if (body.contains(word) || old.contains(word)) throw std::runtime_error("complex-body");

        auto line_change=std::count(body.begin(),body.end(),'\n')-std::count(old.begin(),old.end(),'\n');
        if (line_change && (after.contains("__LINE__") || after.contains("source_location") ||
                            after.contains("__builtin_LINE"))) throw std::runtime_error("line-sensitive");
        String saved=after;
        project_fragment=true;
        project_parsed=project_lowered=0;
        J::edit_id=id;
        J::visits=J::generated=J::published=J::callers=0;
        J::candidate.clear(); J::changed.clear(); J::description.clear();
        if (prog.strings->size()!=mod.strings.size()) throw std::runtime_error("string-pool");
        auto started=Clock::now();
        auto& prev=versions[fn];
        auto revision=std::make_unique<Revision>();
        EditScope scratch(*revision,*prog.strings,mod);
        auto parser=project_parser->fork_fragment();
        auto* next=parser->parse_fragment(fn,prev ? prev->tree : fn,s.unit,s.token,s.sequence,body,s.conditional_source);
        revision->tree=next;
        project_parser->recycle_fragment(*parser);
        parser.reset();
        auto parsed=Clock::now();
        while (mod.strings.size()<prog.strings->size()) {
            mod.strings.push_back(prog.strings->at(mod.strings.size()));
            mod.string_used.push_back(false);
        }
        auto* fresh=IR::Lowerer::project_lower(prog,lo,mod,next);
        auto lowered=Clock::now();
        fresh->reachable=original->reachable;
        if (fresh->global_uses.escaped!=original->project_escaped ||
            fresh->global_uses.taken_in!=original->project_taken)
            throw std::runtime_error("global-use");
        auto funcs=std::move(mod.funcs);
        mod.funcs={fresh};
        Backend::Executable exe(co);
        IR::optimize(mod,0,&exe);
        if (diag_errors() || mod.funcs.size()!=1) throw std::runtime_error("fragment-lowering");
        auto generated=Clock::now();
        revision->strings.reserve(prog.strings->size()-scratch.first);
        for (usize i=scratch.first;i<prog.strings->size();++i)
            revision->strings.push_back(std::move((*prog.strings)[i]));
        J::capture(mod);
        if (std::getenv("RUTIS_FTLC_TIMING")) {
            auto us=[](auto a,auto b) {return std::chrono::duration<double,std::micro>(b-a).count();};
            std::fprintf(stderr,"  parse + sema %.1f us\n  lower to IR %.1f us\n  optimize + codegen %.1f us\n  link + publish %.1f us\n",
                us(started,parsed),us(parsed,lowered),us(lowered,generated),us(generated,Clock::now()));
        }
        J::ids.erase(fresh);
        IR::release_body(*fresh);
        fresh->cross_users.clear();
        IR::project_ir.clear_session();
        mod.funcs=std::move(funcs);
        // Nothing references the prior revision after the new body is
        // linked. Reclaim that body only, leaving unrelated ASTs resident.
        if (prev) ++project_released;
        prev=std::move(revision);
        project_regions=versions.size();
        project_ast=0;
        for (auto& [key,v]:versions) project_ast+=v->storage.storage_bytes();
        for (auto& other:ranges) if (other.start>s.end) {
            other.start=other.start-r+end;
            other.end=other.end-r+end;
        }
        s.end=stop;
        s.line_delta+=line_change;
        before=std::move(saved);
    }
};
