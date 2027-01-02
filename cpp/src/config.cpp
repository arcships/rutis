#include <rutis/config.hpp>

#include <algorithm>
#include <charconv>
#include <cmath>
#include <numeric>
#include <optional>
#include <functional>
#include <stdexcept>

namespace rutis {
namespace {
using Parts = std::vector<const Json*>;
using Strings = std::vector<std::string>;
struct Segment {
    std::string key;
    size_t index = 0;
    bool indexed;
    Segment(const std::string& name) : key(name), indexed(false) {}
    Segment(size_t i) : index(i), indexed(true) {}
    bool operator<(const Segment& b) const {
        if (indexed!=b.indexed) return !indexed;
        return indexed ? index<b.index : key<b.key;
    }
};
using Path = std::vector<Segment>;
using Issues = std::map<Path,Strings>;
using Tried = std::map<const Json*,std::optional<Json>>;

Strings scalars(const std::string& text) {
    Strings out;
    for (auto c : text) {
        if ((c & 0xc0) != 0x80) out.emplace_back();
        out.back() += c;
    }
    return out;
}
std::string suggestion(const std::string& key, const Names& known) {
    auto a = scalars(key);
    if (a.size() < 3 || a.size() > 256) return {};
    size_t best = a.size() < 7 ? 2 : 3;
    std::string found;
    for (auto& name : known) {
        auto b = scalars(name);
        if (b.size()+best <= a.size() || a.size()+best <= b.size()) continue;
        std::vector<size_t> row(b.size()+1), last, next;
        std::iota(row.begin(),row.end(),0);
        for (size_t i=1;i<=a.size();++i) {
            next = {i};
            for (size_t j=1;j<=b.size();++j) {
                auto n = std::min({row[j]+1,next[j-1]+1,row[j-1]+(a[i-1]!=b[j-1])});
                if (i>1 && j>1 && a[i-1]==b[j-2] && a[i-2]==b[j-1]) n = std::min(n,last[j-2]+1);
                next.push_back(n);
            }
            last.swap(row);
            row.swap(next);
        }
        if (row.back() < best) { best = row.back(); found = name; }
    }
    return found.empty() ? "" : " (did you mean " + found + "?)";
}
std::string shown(const Json& v) {
    if (v.is_object()) return "an object";
    if (v.is_array()) return "an array of " + std::to_string(v.size());
    if (v.is_string()) {
        auto& s = v.text();
        size_t count = 0;
        for (size_t i=0; i<s.size(); ++i)
            if ((s[i]&0xc0)!=0x80 && ++count > 40) return Json(s.substr(0,i)+"\xe2\x80\xa6").dump();
    }
    if (v.is_number_float()) {
        double n = v.get<double>();
        if (n == 0) return "0";
        char buf[128];
        auto format = std::abs(n) >= 1e-6 && std::abs(n) < 1e21 ? std::chars_format::fixed : std::chars_format::scientific;
        auto result = std::to_chars(buf,buf+sizeof(buf),n,format);
        std::string s(buf,result.ptr);
        auto e = s.find("e-0");
        if (e != s.npos) s.erase(e+2,1);
        return s;
    }
    return v.dump();
}
std::string display(const Path& path) {
    std::string out;
    for (auto& part : path) {
        auto& key=part.key;
        if (!part.indexed && !key.empty() && !std::isdigit(static_cast<unsigned char>(key[0])) &&
            key.find_first_not_of("_abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789")==key.npos) {
            if (!out.empty()) out += ".";
            out += key;
            continue;
        }
        if (out.empty()) out = "config";
        out += "[" + (part.indexed ? std::to_string(part.index) : Json(key).dump()) + "]";
    }
    return out.empty() ? "config" : out;
}
Strings render(const Issues& issues, bool cap) {
    Strings out;
    Names unique;
    for (auto& [path,messages] : issues) for (auto& message : messages) {
        auto text = "config: " + display(path) + " " + message;
        if (unique.insert(text).second) out.push_back(text);
    }
    if (cap && out.size() > 20) {
        auto n = out.size()-20;
        out.resize(20);
        out.push_back("config: and " + std::to_string(n) + " more problems");
    }
    return out;
}
std::string joined(const Strings& options) {
    if (options.empty()) return "another accepted value";
    if (options.size()==2) return options[0]+" or "+options[1];
    std::string s = options.size()>2 ? "one of " : "";
    for (size_t i=0;i<options.size();++i) s += (i ? ", " : "") + options[i];
    return s;
}
Strings types(const Json& part) {
    static const Names valid{"string","object","array","boolean","integer","number","null"};
    Strings out;
    if (!part.contains("type")) return out;
    auto& type=part.at("type");
    if (type.is_string() && valid.contains(type.text())) out.push_back(type.text());
    if (type.is_array()) for (auto& t : type)
        if (t.is_string() && valid.contains(t.text())) out.push_back(t.text());
    return out;
}
std::string article(const std::string& t) {
    if (t=="null") return t;
    return (t=="integer" || t=="object" || t=="array" ? "an " : "a ") + t;
}
bool matches(const std::string& t, Json& v) {
    if (t=="number") return v.is_number();
    if (t=="integer" && v.is_number()) {
        if (v.is_number_integer()) return true;
        auto d = v.get<double>();
        if (std::trunc(d)!=d) return false;
        if (d>=-0x1p63 && d<0x1p63) v=static_cast<int64_t>(d);
        return true;
    }
    return t==v.type_name();
}

struct Document {
    const Json& root;
    Issues errors, warnings;
    size_t visits = 0;
    Parts parts(const Parts& schemas) const {
        Parts out;
        std::set<const Json*> visited;
        std::function<void(const Json&)> collect = [&](auto& s) {
            if (!s.is_object() || !visited.insert(&s).second) return;
            if (visited.size()>1024) throw std::runtime_error("too many schema references");
            out.push_back(&s);
            auto ref = s.value("$ref","");
            if (ref.starts_with('#')) {
                try { collect(root.pointer(ref.substr(1))); }
                catch (const std::out_of_range&) {}
            }
            if (s.contains("allOf")) for (auto& member : s.at("allOf")) collect(member);
        };
        for (auto s : schemas) collect(*s);
        return out;
    }
    Strings choices(const Json& branch) const {
        Strings out;
        for (auto s : parts({&branch})) {
            if (s->contains("const")) return {shown(s->at("const"))};
            if (s->contains("enum")) for (auto& x : s->at("enum")) out.push_back(shown(x));
            else for (auto& type : types(*s)) out.push_back(article(type));
            if (!out.empty()) return out;
        }
        return {"another accepted value"};
    }
    static bool initial(const Parts& schemas, Json& v) {
        for (auto s : schemas) if (s->contains("default")) { v = s->at("default"); return true; }
        return false;
    }

    void visit(const Parts& schemas, Json& v, Path path, Issues& sink, Tried& tried, bool trial, unsigned depth) {
        if (depth>128 || ++visits > 100000) throw std::runtime_error("config schema traversal limit");
        auto nodes = parts(schemas);
        auto wrong = [&](const std::string& expected) {
            sink[path].push_back("should be " + expected + ", got " + shown(v));
        };
        for (auto s : nodes) {
            auto names = types(*s);
            if (!names.empty() && std::none_of(names.begin(),names.end(),[&](auto& t){ return matches(t,v); })) {
                for (auto& t : names) t=article(t);
                wrong(joined(names));
                return;
            }
        }
        std::map<std::string,Parts> properties;
        Names required,known;
        Parts items;
        const Json* extra = nullptr;
        for (auto s : nodes) {
            if (s->contains("const") && s->at("const")!=v) wrong(shown(s->at("const")));
            if (s->contains("enum")) {
                auto& list = s->at("enum");
                if (std::find(list.begin(),list.end(),v)==list.end()) wrong(joined(choices(*s)));
            }
            if (v.is_number()) {
                if (s->contains("minimum") && v<s->at("minimum")) wrong("at least "+shown(s->at("minimum")));
                if (s->contains("maximum") && v>s->at("maximum")) wrong("at most "+shown(s->at("maximum")));
            }
            for (auto word : {"anyOf","oneOf"}) if (s->contains(word)) {
                Strings options;
                bool passed = false;
                for (auto& branch : s->at(word)) {
                    auto [it,fresh] = tried.try_emplace(&branch);
                    if (fresh) {
                        auto copy = v;
                        Issues problems;
                        visit({&branch},copy,path,problems,tried,true,depth+1);
                        if (problems.empty()) it->second=std::move(copy);
                    }
                    if (it->second) { v = *it->second; passed=true; break; }
                    for (auto& option : choices(branch))
                        if (std::find(options.begin(),options.end(),option)==options.end()) options.push_back(option);
                }
                if (!passed) wrong(joined(options));
            }
            if (s->contains("properties")) for (auto& [name,prop] : s->at("properties").items()) {
                properties[name].push_back(&prop);
                known.insert(name);
            }
            if (s->contains("required")) for (auto& key : s->at("required")) required.insert(key.get<std::string>());
            if (s->contains("items") && s->at("items").is_object()) items.push_back(&s->at("items"));
            if (!extra && s->contains("additionalProperties")) extra=&s->at("additionalProperties");
        }
        if (v.is_object()) {
            if (!trial) for (auto& [name,sub] : properties) if (!v.contains(name)) {
                Json value;
                if (initial(parts(sub),value)) v[name]=std::move(value);
            }
            for (auto& name : required) if (!v.contains(name)) {
                auto child=path;
                child.emplace_back(name);
                sink[child].push_back("is required");
            }
            for (auto& [name,value] : v.items()) {
                auto child=path;
                child.emplace_back(name);
                Tried nested;
                if (known.contains(name)) visit(properties.at(name),value,child,sink,nested,trial,depth+1);
                else if (extra && extra->is_object()) visit({extra},value,child,sink,nested,trial,depth+1);
                else if ((extra && *extra==false) || (!extra && !known.empty() && !trial)) {
                    (extra ? sink : warnings)[child].push_back("is not a config key"+suggestion(name,known));
                }
            }
        } else if (v.is_array() && !items.empty()) {
            for (size_t i=0;i<v.size();++i) {
                auto child=path;
                child.emplace_back(i);
                Tried nested;
                visit(items,v.at(i),child,sink,nested,trial,depth+1);
            }
        }
    }
};
} // namespace
ConfigResult check_config(const Json& schema, Json config) {
    if (schema.is_null()) return {std::move(config),{},{}};
    Document doc{schema,{},{}};
    auto nodes = doc.parts({&schema});
    if (config.is_null() && !doc.initial(nodes,config)) {
        for (auto s : nodes) if (s->contains("type")) {
            auto names = types(*s);
            if (std::find(names.begin(),names.end(),"object")!=names.end()) config=Json::object();
            break;
        }
    }
    Tried tried;
    doc.visit({&schema},config,{},doc.errors,tried,false,0);
    if (config.is_null() && !doc.errors.empty()) doc.errors = {{Path{},{"is required"}}};
    return {std::move(config),render(doc.errors,true),render(doc.warnings,false)};
}
} // namespace rutis
