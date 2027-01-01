// Included before FTLC's x64 back end, after the parser and include expander.
// All units and quoted includes in a pass read the same immutable snapshot.
namespace Ftl::ProjectFiles {
using Files=UnorderedMap<String,String>;
inline Files base, current;
struct Span {
    u32 first, left, last, right;
    Func* fn;
    usize unit, token;
    u32 sequence;
    usize start=0, end=0;
    i64 line_delta=0;
    String conditional_source;
};
inline UnorderedMap<String,Vec<Span>> spans;
inline UnorderedMap<String,String> declarations;
inline Vec<String> units;
String relative(String path) {
    for (char& c:path) if (c=='\\') c='/';
    auto i=path.rfind("/cpp/");
    return i==String::npos ? path : path.substr(i+1);
}
void init() {
    auto add=[](const char* path,const char* code) {
        base[path]=code;
        String name=path;
        if (name.ends_with(".cpp") && name.starts_with("cpp/src/") &&
            name!="cpp/src/main.cpp" && name!="cpp/src/no_network.cpp")
            units.push_back(name);
    };
#include "project_sources.inc"
    std::sort(units.begin(),units.end());
    units.push_back("cpp/src/main.cpp");
    units.push_back("cpp/project/stub.cpp");
    current=base;
}
void check(bool first) {
    for (auto& [file,src]:current) {
        auto& ranges=spans[file];
        std::sort(ranges.begin(),ranges.end(),[](const Span& a,const Span& b) {
            return a.first==b.first ? a.left<b.left : a.first<b.first;
        });
        Vec<usize> lines={0,0};
        for (usize i=0;i<src.size();++i) if (src[i]=='\n') lines.push_back(i+1);
        String outside;
        usize end=0;
        for (auto& r:ranges) {
            if (r.last>=lines.size() || !r.first || !r.left || !r.right) continue;
            auto a=lines[r.first]+r.left-1,b=lines[r.last]+r.right-1;
            if (a<end || b<=a || b>=src.size() || src[a]!='{' || src[b]!='}') continue;
            r.start=a; r.end=b;
            auto body=StringView(src).substr(a,b-a+1);
            if (body.contains('#')) r.conditional_source=String(body);
            outside.append(src,end,a+1-end);
            end=b;
        }
        outside.append(src,end,src.size()-end);
        if (first) declarations[file]=std::move(outside);
        else if (declarations.at(file)!=outside)
            throw std::runtime_error("rebuild-required declarations "+file);
    }
}
// Diagnostics for a failed speculative parse come from a fresh full pass.
// For queries translate frozen source coordinates without changing symbol ids.
u32 display_line(const String& file,u32 line) {
    i64 current_line=line;
    if (auto it=spans.find(file);it!=spans.end())
        for (const auto& r:it->second) if (r.last<line) current_line+=r.line_delta;
    return u32(current_line);
}
// The ordinal of the enclosing definition survives insertions of body lines.
u32 ordinal(const String& file,u32 line) {
    u32 count=0;
    for (const auto& r:spans[file]) if (r.last<line) ++count;
    return count;
}
}
void Ftl::project_span(SrcLoc a,SrcLoc b,void* fn,usize unit,usize token,u32 sequence) {
    if (project_fragment) return;
    const char* f=nullptr;
    const char* g=nullptr;
    u32 first=0,last=0;
    if (!diag_line_file(a.line,&f,&first) || !diag_line_file(b.line,&g,&last) || !f || !g) return;
    auto file=ProjectFiles::relative(f);
    if (file!=ProjectFiles::relative(g) || !ProjectFiles::current.contains(file)) return;
    ProjectFiles::spans[file].push_back({first,a.col,last,b.col,static_cast<Func*>(fn),unit,token,sequence});
}
#include "parse_fragment.inc"
namespace {
const String& project_source(const char* path) {
    using namespace Ftl::ProjectFiles;
    auto key=relative(path);
    auto it=current.find(key);
    if (it==current.end()) throw std::runtime_error("rebuild-required include "+key);
    return it->second;
}
}
