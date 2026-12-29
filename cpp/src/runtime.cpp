#include <rutis/runtime.hpp>
#include <rutis/value.hpp>
#include <stdexcept>
#include "paths.hpp"
#include <algorithm>
#include <cstdlib>

namespace rutis {
NativeModule load_rust_module(const std::filesystem::path&,const std::string&);
namespace {
using namespace detail;
RuntimeCommand base_command(const std::string& lang, const Json& settings, const fs::path& base) {
    auto project = resolve_path(base,path_of(settings.value("project","."))).lexically_normal();
    return {{},project,project,lang,{}};
}

RuntimePlan python(const std::string& entry, const Json& settings, const fs::path& base) {
    auto cmd = base_command("py",settings,base);
    auto project = cmd.cwd;
#if defined(_WIN32) || defined(__ftl_windows__)
    auto venv = project / ".venv/Scripts/python.exe";
    std::string interpreter = "python";
#else
    auto venv = project / ".venv/bin/python";
    std::string interpreter = "python3";
#endif
    if (fs::exists(venv)) interpreter = utf8(venv);
    if (settings.contains("python")) {
        auto p = path_of(settings.at("python").get<std::string>());
        interpreter = utf8(p.has_parent_path() ? resolve_path(base,p) : p);
    }
    if (auto source = std::getenv("RUTIS_PYTHON_PATH")) cmd.python_path = utf8(full_path(path_of(source)));
    auto module = entry;
    std::replace(module.begin(),module.end(),'.','/');
    auto source = project/path_of(module);
#if defined(_WIN32) || defined(__ftl_windows__)
    const char delimiter=';';
#else
    const char delimiter=':';
#endif
    auto search=[&](const fs::path& dir){
        if (!cmd.python_path.empty()) cmd.python_path+=delimiter;
        cmd.python_path+=utf8(dir);
    };
    if (fs::is_directory(project/"src") && !fs::exists(source) && !fs::exists(path_of(utf8(source)+".py"))) {
        source=project/"src"/path_of(module);
        search(project/"src");
    }
    if (settings.value("packages",false) && module.find('/')==module.npos) {
        auto installed=project/".rutis/packages";
        if (fs::is_regular_file(installed/path_of(module+".py"))) {
            if (fs::exists(source) || fs::exists(path_of(utf8(source)+".py")))
                throw std::runtime_error("ambiguous Python module: "+entry);
            source=installed/path_of(module);
            search(installed);
        }
    }
    if (fs::is_directory(source)) source /= "__init__.py";
    else source += ".py";
    // Never write plugin bytecode. If an earlier interpreter left a cache
    // beside the module, bypass it even for same-size, same-second edits.
    cmd.argv = {interpreter,"-B"};
    if (fs::exists(source.parent_path()/"__pycache__") || std::getenv("PYTHONPYCACHEPREFIX"))
        cmd.argv.insert(cmd.argv.end(),{"-X","pycache_prefix="+utf8(project/".rutis-no-cache")});
    cmd.argv.insert(cmd.argv.end(),{"-m","rutis"});
    RuntimePlan plan{entry,{std::move(cmd)},{source}};
    if (source.filename()=="__init__.py") {
        for (auto& child : fs::recursive_directory_iterator(source.parent_path()))
            if (child.is_regular_file() && child.path().extension()==".py" && child.path()!=source)
                plan.sources.push_back(child.path());
    }
    return plan;
}

RuntimeRegistry::Adapter script(bool node) {
    return [node](std::string name, const Json& settings, const fs::path& base) {
        auto cmd = base_command(node ? "node" : "bun",settings,base);
        auto project = cmd.cwd;
        auto package = project / (node ? "node_modules/@arcships/rutis-runtime" : "node_modules/@arcships/rutis-bun");
        if (settings.contains("runtime")) package = resolve_path(base,path_of(settings.at("runtime").get<std::string>()));
        else if (!fs::exists(package)) {
            if (auto path = std::getenv(node ? "RUTIS_NODE_RUNTIME" : "RUTIS_BUN_RUNTIME"))
                package = full_path(path_of(path));
        }
        auto entry = package/(node ? "src/runner.mjs" : "src/main.ts");
        if (!fs::exists(entry)) throw std::runtime_error("runtime not installed: " + utf8(entry));
        if (node) {
            cmd.cwd = package;
            cmd.anchor = project/"package.json";
            cmd.argv = {"node","--import","tsx",utf8(entry)};
        } else cmd.argv = {settings.value("program","bun"),"--no-install","--no-env-file",utf8(entry)};
        if (name.starts_with("./") || name.starts_with("../"))
            name = utf8((base/path_of(name)).lexically_normal());
        RuntimePlan plan{name,{std::move(cmd)},{}};
        if (auto source=resolve_path(base,path_of(name)); fs::is_regular_file(source)) plan.sources.push_back(source);
        return plan;
    };
}

RuntimeRegistry::Adapter compiled(const std::string& lang) {
    return [lang](const std::string& name, const Json& settings, const fs::path& base) {
        RuntimePlan plan{name,{},{}};
        for (auto& path : settings.at("binaries")) {
            auto binary = resolve_path(base,path_of(path.get<std::string>()));
            auto cmd = base_command(lang,settings,base);
            if (!fs::is_regular_file(binary)) throw std::runtime_error("missing executable: " + utf8(binary));
            cmd.argv = {utf8(binary)};
            cmd.replaceable_image = lang == "rust";
            for (auto c : utf8(binary.stem())) {
                if (c >= 'A' && c <= 'Z') c += 'a'-'A';
                cmd.endpoint += (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ? c : '-';
            }
            cmd.endpoint.insert(lang.size(), "-");
            plan.candidates.push_back(std::move(cmd));
            plan.sources.push_back(binary);
        }
        return plan;
    };
}

RuntimePlan rust_plan(const std::string& name, const Json& settings, const fs::path& base,bool native) {
    if (!native && settings.contains("binaries")) return compiled("rust")(name,settings,base);
    if (name.empty() || name.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_")!=name.npos)
        throw std::runtime_error("invalid Rust module: "+name);
    auto cmd=base_command("rust",settings,base);
#if defined(_WIN32) || defined(__ftl_windows__)
    const auto entry=path_of(name)/(native?"bin/plugin.dll":"bin/plugin.exe");
#elif defined(__APPLE__)
    const auto entry=path_of(name)/(native?"bin/plugin.dylib":"bin/plugin");
#else
    const auto entry=path_of(name)/(native?"bin/plugin.so":"bin/plugin");
#endif
    auto binary=cmd.cwd/entry;
    auto installed=cmd.cwd/".rutis/packages"/entry;
    if (settings.value("packages",false) && fs::is_regular_file(installed)) {
        if (fs::is_regular_file(binary)) throw std::runtime_error("ambiguous Rust module: "+name);
        binary=installed;
    }
    if (!fs::is_regular_file(binary))
        throw std::runtime_error((native?"missing native Rust plugin: ":"missing Rust plugin: ")+name+", run build or install");
    if (native) {
        RuntimePlan plan{utf8(binary),{},{binary}};
        plan.instantiate=[binary,name]{return load_rust_module(binary,name);};
        return plan;
    }
    cmd.endpoint="rust-"+name;
    std::replace(cmd.endpoint.begin(),cmd.endpoint.end(),'_','-');
    cmd.argv={utf8(binary)};
    cmd.replaceable_image=true;
    return RuntimePlan{name,{std::move(cmd)},{binary}};
}
} // namespace

RuntimePlan cpp_module(const std::string&, const Json&, const std::filesystem::path&);
RuntimeRegistry::RuntimeRegistry() {
    add("cpp",cpp_module);
    add("py",python);
    add("node",script(true));
    add("bun",script(false));
    add("rust",[](auto& n,auto& s,auto& p){return rust_plan(n,s,p,false);});
    add("rust-native",[](auto& n,auto& s,auto& p){return rust_plan(n,s,p,true);});
    add("go",compiled("go"));
    add("swift",compiled("swift"));
}
void RuntimeRegistry::add(std::string prefix, Adapter adapter) {
    if (!adapter || prefix.empty() || prefix=="file" || prefix.find(':')!=prefix.npos)
        throw std::invalid_argument("invalid runtime adapter: " + prefix);
    if (!adapters_.emplace(prefix,std::move(adapter)).second)
        throw std::invalid_argument("duplicate runtime: " + prefix);
}
const RuntimeRegistry::Adapter& RuntimeRegistry::at(const std::string& prefix) const {
    auto it=adapters_.find(prefix);
    if (it==adapters_.end()) throw std::invalid_argument("unknown runtime: " + prefix);
    return it->second;
}
} // namespace rutis
