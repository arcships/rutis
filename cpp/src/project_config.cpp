#include "loader.hpp"
#include "paths.hpp"
#include <algorithm>
#include <charconv>
#include <fstream>

namespace rutis::detail {
namespace {
// Conventional local development entry points. Do not edit or install the
// project. An explicit row name always wins over discovery.
std::string unquote(std::string s) {
    auto first=s.find_first_not_of(" \t\r\n\"'");
    if (first==s.npos) return {};
    return s.substr(first,s.find_last_not_of(" \t\r\n\"'")-first+1);
}
void development(const fs::path& dir, Json& doc) {
    auto py=dir/"pyproject.toml";
    auto js=dir/"package.json";
    std::string id, name;
    if (fs::exists(py)) {
        std::ifstream in(py);
        std::string section,line,module;
        while (std::getline(in,line)) {
            line=unquote(line.substr(0,line.find('#')));
            if (line.empty()) continue;
            if (line.front()=='[') { section=line; continue; }
            auto at=line.find('=');
            if (at==line.npos) continue;
            auto key=unquote(line.substr(0,at)), value=unquote(line.substr(at+1));
            if (section=="[project]" && key=="name") id=value;
            if (section=="[project.entry-points.\"rutis.plugins\"]" && (module.empty() || key==id))
                module=value.substr(0,value.find(':'));
        }
        if (module.empty()) {
            module=id;
            for (auto& ch : module) if (ch=='-') ch='_';
        }
        if (!module.empty()) name="py:"+module;
    } else if (fs::exists(js)) {
        auto pkg=Json::parse(std::ifstream(js));
        id=pkg.value("name","");
        auto entry=pkg.value("main","");
        if (entry.empty()) for (auto path : {"src/index.ts","src/index.mjs","src/index.js","index.mjs","index.js"})
            if (fs::is_regular_file(dir/path)) { entry=path; break; }
        if (!entry.empty()) {
            auto bun=fs::exists(dir/"bun.lock") || fs::exists(dir/"node_modules/@arcships/rutis-bun");
            name=std::string(bun ? "bun:" : "node:")+(entry.starts_with("./") ? entry : "./"+entry);
        }
    }
    if (name.empty() || id.empty()) return;
    if (!doc.contains("rows")) doc["rows"]=Json::array();
    for (auto& row : doc.at("rows")) if (row.is_object() && row.contains("id") && row.at("id")==id) {
        if (!row.contains("name") && !row.value("group",false)) row["name"]=name;
        return;
    }
    if (doc.at("rows").empty()) doc.at("rows").push_back({{"id",id},{"name",name}});
}

void fields(const Json& object,const std::string& path,const Names& allowed) {
    if (!object.is_object()) throw std::runtime_error(path+": expected object");
    for (auto& [key,v] : object.items()) if (!allowed.contains(key))
        throw std::runtime_error(path+"."+key+": unknown field");
}
void string_field(const Json& v,const std::string& path) {
    if (!v.is_string() || v.text().empty() || v.text().find('\0')!=std::string::npos)
        throw std::runtime_error(path+": expected a non-empty string");
}
bool decimal(const std::string& value,unsigned limit) {
    unsigned n=0;
    auto end=value.data()+value.size();
    auto part=std::from_chars(value.data(),end,n);
    return part.ptr==end && part.ec==std::errc{} && n<=limit;
}
bool ip4(const std::string& ip) {
    size_t start=0;
    for (int i=0;i<4;++i) {
        auto end=ip.find('.',start);
        auto part=ip.substr(start,end-start);
        if ((i==3)!=(end==ip.npos) || (part.size()>1 && part[0]=='0') || !decimal(part,255)) return false;
        start=end+1;
    }
    return true;
}
bool ip6(const std::string& ip) {
    if (ip.empty() || ip.find(":::")!=ip.npos || (ip.front()==':' && !ip.starts_with("::")) ||
        (ip.back()==':' && !ip.ends_with("::"))) return false;
    auto gap=ip.find("::");
    if (gap!=ip.npos && ip.find("::",gap+2)!=ip.npos) return false;
    size_t parts=0;
    for (size_t start=0;start<ip.size();) {
        auto end=ip.find(':',start);
        auto part=ip.substr(start,end-start);
        if (!part.empty()) {
            if (end==ip.npos && part.find('.')!=ip.npos && ip4(part)) parts+=2;
            else if (part.size()>4 || part.find_first_not_of("abcdefABCDEF0123456789")!=part.npos) return false;
            else ++parts;
        }
        if (end==ip.npos) break;
        start=end+1;
    }
    return gap==ip.npos ? parts==8 : parts<8;
}
bool address(const std::string& value) {
    auto sep=value.rfind(':');
    if (sep==value.npos || !decimal(value.substr(sep+1),65535)) return false;
    auto ip=value.substr(0,sep);
    if (ip.starts_with("[") && ip.ends_with("]")) return ip6(ip.substr(1,ip.size()-2));
    return ip4(ip);
}
void check_row_names(const Json& rows,const std::string& path) {
    if (!rows.is_array()) throw std::runtime_error(path+" must be an array");
    size_t i=0;
    for (auto& row : rows) {
        auto where=path+"["+std::to_string(i++)+"]";
        if (!row.is_object()) throw std::runtime_error(where+": expected row object");
        if (row.contains("id") && row.at("id").is_string()) where+=" (id "+row.at("id").dump()+")";
        if (row.contains("name") && row.at("name").is_string()) {
            auto name=row.at("name").text();
            auto colon=name.find(':');
            for (std::string lang : {"go","swift"}) {
                if (name.starts_with(lang+"-") && colon!=name.npos && colon>lang.size()+1)
                    throw std::runtime_error(where+": the row name "+name+" names a "+
                        (lang=="go"?"Go":"Swift")+" binary, which rutis 0.19 removed: write "+lang+
                        name.substr(colon)+"; a plugin name is in one binary only "
                        "(https://github.com/arcships/rutis/blob/main/docs/migration-0.19.md)");
            }
        }
        if (row.value("group",false) && row.contains("config"))
            check_row_names(row.at("config"),where+".config");
    }
}
void adapter(const std::string& name,const Json& settings,const RuntimeRegistry& registry,bool portable) {
    auto path="runtimes."+name;
    if (name=="remote") throw std::runtime_error(path+": use rutis-host/dial or rutis-host/listen connection rows");
    Names allowed{"project","restart"};
    bool binary=name=="go" || name=="swift";
    if (binary) allowed.insert({"dir","binaries","start","idle"});
    else if (name=="py") allowed.insert({"python","packages"});
    else if (name=="node") allowed.insert("runtime");
    else if (name=="bun") allowed.insert({"runtime","program"});
    else if (name=="cpp" || name=="rust-native") allowed.insert("packages");
    else if (name=="rust") allowed.insert({"packages","binaries"});
    else {
        registry.at(name);
        if (!settings.is_object()) throw std::runtime_error(path+": expected object");
        return registry.validate(name,settings);
    }
    fields(settings,path,allowed);
    for (auto& [key,v] : settings.items()) {
        auto at=path+"."+key;
        if (key=="idle") {
            if (!v.is_number_integer() || (!v.is_unsigned() && v.get<int64_t>()<0))
                throw std::runtime_error(at+": expected non-negative seconds");
        } else if (key=="binaries") {
            if (!v.is_array()) throw std::runtime_error(at+": expected array");
            size_t i=0;
            for (auto& p : v) string_field(p,at+"["+std::to_string(i++)+"]");
        } else if (key=="packages") {
            if (!v.is_bool()) throw std::runtime_error(at+": expected boolean");
        } else string_field(v,at);
    }
    auto policy=settings.value("restart","no");
    if (policy!="no" && policy!="exit" && policy!="on-failure")
        throw std::runtime_error(path+".restart: expected no, exit or on-failure");
    if (binary) {
        auto start=settings.value("start","on-demand");
        if (start!="eager" && start!="on-demand")
            throw std::runtime_error(path+".start: expected eager or on-demand");
        if (start=="eager" && settings.contains("idle"))
            throw std::runtime_error(path+".idle: idle does not apply to eager runtimes");
        if (!settings.contains("dir") && settings.value("binaries",Json::array()).empty())
            throw std::runtime_error(path+" needs a dir or binaries");
    }
    if (!portable) registry.at(name);
}
}
void validate_names(const Json& rows) {check_row_names(rows,"rows");}
Json read_layers(const std::vector<fs::path>& paths) {
    Json layers=Json::array();
    for (auto& path : paths) {
        std::ifstream in(path);
        if (!in) throw std::runtime_error("cannot open layer "+utf8(path));
        auto doc=Json::parse(in);
        if (doc.is_object()) {
            fields(doc,utf8(path),{"format","rows"});
            if (doc.contains("format") && doc.at("format")!=1) throw std::runtime_error("unknown layer format");
            validate_names(doc.at("rows"));
            Json patch={{"insert",doc.at("rows")}};
            doc=Json::array({patch});
        }
        if (!doc.is_array()) throw std::runtime_error(utf8(path)+": expected patch array or row layer");
        layers.push_back({{"name",utf8(path)},{"patches",doc}});
    }
    return layers;
}
Json read(const fs::path& file, const RuntimeRegistry& registry,bool portable) try {
    std::ifstream stream(file);
    bool dev=file.filename()=="rutis.dev.json";
    if (!stream && (!dev || fs::exists(file))) throw std::runtime_error("cannot open " + utf8(file));
    auto doc = stream ? Json::parse(stream) : Json::object();
    if (dev && doc.is_object()) development(file.parent_path(),doc);
    if (!stream && !doc.contains("rows")) throw std::runtime_error("no project entry point: " + utf8(file));
    return validate_document(std::move(doc),registry,portable);
} catch (const std::exception& e) {
    throw std::runtime_error(utf8(file)+": "+e.what());
}
Json validate_document(Json doc,const RuntimeRegistry& registry,bool portable) {
    if (!doc.is_object()) throw std::runtime_error("expected a rutis.json object");
    if (doc.contains("format") && doc["format"] != 1)
        throw std::runtime_error("this file is format " + doc["format"].dump() +
                                 ", this rutis-host reads up to 1: upgrade rutis-host");
    for (auto& [field, value] : doc.items()) {
        static const Names allowed{"format","runtimes","rows","installed","events","id","listen","observability"};
        if (!allowed.contains(field)) throw std::runtime_error("unsupported host field: " + field);
    }
    check_row_names(doc.value("rows",Json::array()),"rows");
    auto events = doc.value("events",Json::object());
    if (!events.is_object()) throw std::runtime_error("events must be an object");
    for (auto& [name,rule] : events.items()) {
        if (name.empty() || name.starts_with("rutis/") || name.starts_with("internal/"))
            throw std::runtime_error("reserved event: " + name);
        static const Names modes{"emit","serial","parallel","bail","waterfall"};
        if (!rule.is_object() || !modes.contains(rule.value("mode","")))
            throw std::runtime_error("invalid event mode: " + name);
        auto policy = rule.value("on_mismatch","warn");
        if (policy!="warn" && policy!="error") throw std::runtime_error("invalid event policy: " + name);
        for (auto& [key,v] : rule.items()) if (key!="mode" && key!="on_mismatch")
            throw std::runtime_error("invalid event field: " + key);
    }
    auto obs=doc.value("observability",Json::object());
    fields(obs,"observability",{"mode","source_map"});
    if (obs.contains("source_map") && !obs.at("source_map").is_bool())
        throw std::runtime_error("observability.source_map: expected boolean");
    if (obs.contains("mode")) string_field(obs.at("mode"),"observability.mode");
    auto mode=obs.value("mode","off");
    if (mode!="off" && mode!="metrics" && mode!="sampled")
        throw std::runtime_error("observability.mode: expected off, metrics or sampled");
    auto installed=doc.value("installed",Json::object());
    if (!installed.is_object()) throw std::runtime_error("installed: expected object");
    for (auto& [name,record] : installed.items()) {
        auto path="installed."+name;
        auto colon=name.find(':');
        static const Names languages{"py","go","bun","swift","cpp","rust","rust-native"};
        if (name.empty() || (colon!=name.npos && (colon+1==name.size() || !languages.contains(name.substr(0,colon)))) ||
            name.starts_with("./") || name.starts_with("../") || name.starts_with("/"))
            throw std::runtime_error(path+": expected package row name");
        fields(record,path,{"from"});
        string_field(record.value("from",Json(nullptr)),path+".from");
    }
    auto listen=doc.value("listen",Json::array());
    if (!listen.is_array()) throw std::runtime_error("listen must be an array");
    Names listeners;
    size_t i=0;
    for (auto& item : listen) {
        auto path="listen["+std::to_string(i++)+"]";
        fields(item,path,{"name","address","cert","key"});
        for (auto k : {"name","address"}) string_field(item.value(k,Json(nullptr)),path+"."+k);
        auto name=item.at("name").text();
        if (!listeners.insert(name).second) throw std::runtime_error(path+".name: duplicate listener "+name);
        if (!address(item.at("address").text()))
            throw std::runtime_error(path+".address: expected IP:port or [IPv6]:port");
        if (item.contains("cert")!=item.contains("key"))
            throw std::runtime_error(path+": need both cert and key");
        if (item.contains("cert")) for (auto k : {"cert","key"}) string_field(item.at(k),path+"."+k);
    }
    if (doc.contains("id")) string_field(doc.at("id"),"id");
    auto endpoint=doc.value("id","host");
    if (endpoint.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=endpoint.npos)
        throw std::runtime_error("invalid host endpoint id");
    auto runtimes=doc.value("runtimes",Json::object());
    if (!runtimes.is_object()) throw std::runtime_error("runtimes must be an object");
    for (auto& [name,settings] : runtimes.items()) adapter(name,settings,registry,portable);
    return doc;
}

std::string portable_path(const fs::path& p) {
    auto s=utf8(p);
#if defined(_WIN32) || defined(__ftl_windows__)
    std::replace(s.begin(),s.end(),'\\','/');
#endif
    return s;
}
std::string file_url(const fs::path& path) {
    auto input=portable_path(path);
    std::string result=input.starts_with("/") ? "file://" : "file:///";
    static const char hex[]="0123456789ABCDEF";
    for (unsigned char ch : input) {
        if ((ch>='a' && ch<='z') || (ch>='A' && ch<='Z') || (ch>='0' && ch<='9') ||
            ch=='-' || ch=='_' || ch=='.' || ch=='~' || ch==':' || ch=='/') result+=char(ch);
        else {result+='%';result+=hex[ch>>4];result+=hex[ch&15];}
    }
    return result;
}
} // namespace rutis::detail

namespace rutis {
Json Host::normalize(const std::filesystem::path& file,const RuntimeRegistry& registry) {
    using namespace detail;
    auto doc=read(file,registry,true);
    auto base=full_path(file).parent_path().lexically_normal();
    auto path=[&](const std::string& s) {
        return portable_path(s=="." ? base : resolve_path(base,path_of(s)));
    };
    doc["format"]=1;
    if (!doc.contains("id")) doc["id"]="host";
    if (!doc.contains("runtimes")) doc["runtimes"]=Json::object();
    if (!doc.contains("listen")) doc["listen"]=Json::array();
    if (!doc.contains("rows")) doc["rows"]=Json::array();
    if (doc.contains("events") && doc.at("events").empty()) doc.erase("events");
    for (auto& [name,opts] : doc.at("runtimes").items()) {
        static const Names known{"py","node","bun","swift","go","rust","rust-native","cpp"};
        if (!known.contains(name)) continue;
        opts["project"]=path(opts.value("project","."));
        for (auto k : {"runtime","dir","program","python"}) if (opts.contains(k)) {
            auto s=opts.at(k).text();
            if ((k==std::string("program") || k==std::string("python")) && !path_of(s).has_parent_path()) continue;
            opts[k]=path(s);
        }
        if (name=="go" || name=="swift") {
            if (!opts.contains("binaries")) opts["binaries"]=Json::array();
            if (!opts.contains("start")) opts["start"]="on-demand";
        }
        if (opts.contains("binaries")) for (auto& p : opts.at("binaries")) p=path(p.text());
        if (opts.value("restart","no")=="no") opts.erase("restart");
    }
    for (auto& item : doc.at("listen")) for (auto k : {"cert","key"})
        if (item.contains(k)) item[k]=path(item.at(k).text());
    for (auto& row : doc.at("rows")) if (row.contains("name") && row.at("name").is_string()) {
        auto name=row.at("name").text();
        if (name.starts_with("./") || name.starts_with("../")) row["name"]=file_url(base/path_of(name.starts_with("./") ? name.substr(2) : name));
    }
    return doc;
}
} // namespace rutis
