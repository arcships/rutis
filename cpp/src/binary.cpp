#include "loader.hpp"
#include "paths.hpp"
#include "process.hpp"
#include <algorithm>
#include <fstream>
#include <iostream>

namespace rutis {
namespace {
std::string lowered(std::string s) {
    for (auto& c : s) if (c>='A' && c<='Z') c+='a'-'A';
    return s;
}
std::string endpoint(const std::string& lang,const fs::path& file) {
    auto name=lowered(utf8(file.filename()));
    if (name.size()>4 && name.ends_with(".exe")) name.resize(name.size()-4);
    std::string id=lang+"-";
    for (unsigned char c : name) {
        if ((c&0xc0)==0x80) continue;
        id+=(c>='a' && c<='z') || (c>='0' && c<='9') ? char(c) : '-';
    }
    return id;
}
bool marked(const fs::path& path,const std::string& language) {
    if (!fs::is_regular_file(path)) return false;
#if defined(_WIN32) || defined(__ftl_windows__)
    if (lowered(utf8(path.extension()))!=".exe") return false;
#else
    using P=fs::perms;
    if ((fs::status(path).permissions() & (P::owner_exec|P::group_exec|P::others_exec))==P::none) return false;
#endif
    // Never run arbitrary neighbours in the discovery folder for inspection.
    // This marker identifies an SDK, it does not authenticate the binary.
    std::ifstream in(path,std::ios::binary);
    std::string bytes,marker="rutis-"+language+"-runtime:1";
    char block[32768];
    while (in) {
        in.read(block,sizeof(block));
        bytes.append(block,size_t(in.gcount()));
        if (bytes.find(marker)!=bytes.npos) return true;
        if (bytes.size()>marker.size()) bytes.erase(0,bytes.size()-marker.size());
    }
    return false;
}
std::string stamp(const fs::path& path) {
    // libc++ uses 128-bit file clock ticks. Keep sub-second changes in
    // the identity without passing a nonstandard integer to Value.
    const auto ticks=fs::last_write_time(path).time_since_epoch().count();
    constexpr int radix=1000000000;
    return Json::array({utf8(path),fs::file_size(path),
                        static_cast<int64_t>(ticks/radix),static_cast<int64_t>(ticks%radix)}).dump();
}
}

RuntimePlan detail::binary_plan(const std::string& language,const std::string& name,
                                const Json& settings,const fs::path& base) {
    RuntimePlan plan{name,{},{}};
    auto cwd=resolve_path(base,path_of(settings.value("project","."))).lexically_normal();
    std::map<std::string,fs::path> named;
    auto consider=[&](const fs::path& path,bool required) {
        auto file=path.lexically_normal();
        if (!required && (utf8(file.filename()).starts_with(".") || fs::is_symlink(file))) return;
        if (!marked(file,language)) {
            if (required) throw std::runtime_error("missing executable or "+language+" SDK marker: "+utf8(file));
            return;
        }
        auto id=endpoint(language,file);
        auto [it,added]=named.emplace(id,file);
        if (!added && it->second!=file)
            throw std::runtime_error("duplicate runtime "+id+": "+utf8(it->second)+" and "+utf8(file));
    };
    auto explicit_files=settings.value("binaries",Json::array());
    for (auto& item : explicit_files) consider(resolve_path(base,path_of(item.text())),true);
    if (settings.contains("dir")) {
        auto directory=resolve_path(base,path_of(settings.at("dir").text()));
        if (!fs::is_directory(directory)) throw std::runtime_error("missing runtime directory: "+utf8(directory));
        for (auto& file : fs::directory_iterator(directory)) consider(file.path(),false);
    }
    for (auto& [id,file] : named) {
        RuntimeCommand cmd{{utf8(file)},cwd,cwd,id,{}};
        // Windows locks active exe files. Stage each version separately.
        cmd.replaceable_image=true;
        plan.candidates.push_back(std::move(cmd));
        plan.sources.push_back(file);
    }
    return plan;
}

void Host::Impl::discover(Candidates& batch,const std::string& lang,const Json& settings,
                          const fs::path& base,const std::string& local,bool refresh) {
    if (!batch.scanned.insert(lang).second) return;
    auto plan=registry.at(lang)("",settings,base);
    auto policy=settings.value("restart","no");
    auto eager=settings.value("start","on-demand")=="eager";
    auto seconds=settings.value("idle",Json(60)).get<uint64_t>();
    for (auto cmd : plan.candidates) {
        cmd.host=local;
        if (cmd.host==cmd.endpoint) throw std::runtime_error("runtime and host have the same endpoint id");
        auto path=path_of(cmd.argv.at(0));
        auto before=stamp(path);
        std::shared_ptr<Runtime> rt;
        if (!refresh) for (auto& [version,prior] : project_state.current.processes) {
            if (prior->binary && prior->binary->stamp==before && prior->command.endpoint==cmd.endpoint &&
                prior->command.cwd==cmd.cwd && prior->command.host==local) {
                rt=std::make_shared<Runtime>(*prior);
                rt->rows.clear();
                break;
            }
        }
        if (!rt) {
            auto output=ChildProcess::manifest(cmd,30s);
            if (stamp(path)!=before) throw std::runtime_error("executable changed during manifest probe: "+utf8(path));
            auto manifest=Json::parse(output);
            auto marker="rutis-"+lang+"-runtime:1";
            if (!manifest.is_object() || manifest.value("manifest",Json(1))!=1)
                throw std::runtime_error(cmd.endpoint+": incompatible manifest, expected format 1");
            if (manifest.value("runtime","")!=marker || !manifest.contains("plugins") ||
                !manifest.at("plugins").is_object() || manifest.at("plugins").empty())
                throw std::runtime_error(cmd.endpoint+": invalid "+lang+" SDK manifest");
            rt=std::make_shared<Runtime>();
            rt->command=cmd;
            rt->version=++serial;
            rt->policy=policy;
            rt->binary=std::make_shared<Binary>(Binary{lang,before,manifest.at("plugins"),eager,
                std::chrono::seconds(std::min<uint64_t>(seconds,3153600000ULL))});
            rt->dormant=true;
        }
        batch.binaries.emplace(cmd.endpoint,rt);
        for (auto& [entry,schema] : rt->binary->plugins.items()) {
            if (entry.empty() || !schema.is_object()) throw std::runtime_error("invalid plugin manifest: "+cmd.endpoint);
            auto key=lang+":"+entry;
            auto [it,added]=batch.entries.emplace(key,rt);
            if (!added) throw std::runtime_error("ambiguous binary for "+key+": "+
                it->second->command.endpoint+" and "+cmd.endpoint);
        }
    }
}
void Host::Impl::activate(Runtime& rt) {
    if (!rt.binary || !rt.dormant || rt.session) return;
    if (stamp(path_of(rt.command.argv.front()))!=rt.binary->stamp)
        throw std::runtime_error(rt.command.endpoint+": executable changed, reload configuration");
    auto& peer=connect(rt);
    for (auto& [name,expected] : rt.binary->plugins.items()) {
        auto schema=peer.control("rows.schema",Json::array({name}));
        if (schema!=expected)
            throw std::runtime_error(rt.command.endpoint+": plugin declaration changed for "+name+", reload configuration");
    }
    rt.started=Clock::now();
    rt.session=&peer;
    rt.dormant=false;
    rt.unused_at=Clock::time_point::max();
}
} // namespace rutis
