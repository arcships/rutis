#include "value_data.hpp"
#include <charconv>
#ifdef __APPLE__
#include <cerrno>
#include <cstdlib>
#include <xlocale.h>
#endif
#include <cmath>
#include <istream>
#include <iterator>
#include <ostream>
#include <stdexcept>

namespace rutis {
namespace {
constexpr unsigned max_depth=256;

// Validate and copy a single UTF-8 character, including the leading byte.
void utf8(std::string& out,const std::string& src,size_t& pos) {
    const auto first=pos;
    unsigned lead=static_cast<unsigned char>(src[pos++]);
    if (lead<0xc2 || lead>0xf4) throw std::invalid_argument("invalid UTF-8");
    unsigned count=lead<0xe0 ? 1 : lead<0xf0 ? 2 : 3;
    if (src.size()-pos<count) throw std::invalid_argument("truncated UTF-8");
    unsigned second=static_cast<unsigned char>(src[pos]);
    if ((lead==0xe0 && second<0xa0) || (lead==0xed && second>=0xa0) ||
        (lead==0xf0 && second<0x90) || (lead==0xf4 && second>=0x90))
        throw std::invalid_argument("invalid UTF-8 scalar");
    for (unsigned i=0;i<count;++i)
        if ((src[pos++]&0xc0)!=0x80) throw std::invalid_argument("invalid UTF-8 continuation");
    out.append(src,first,pos-first);
}
void scalar(std::string& out,unsigned cp) {
    if (cp<128) { out+=static_cast<char>(cp); return; }
    if (cp>=0x10000) {
        out+=static_cast<char>(0xf0|(cp>>18));
        out+=static_cast<char>(0x80|((cp>>12)&63));
    } else if (cp>=0x800) out+=static_cast<char>(0xe0|(cp>>12));
    if (cp>=0x800) out+=static_cast<char>(0x80|((cp>>6)&63));
    else out+=static_cast<char>(0xc0|(cp>>6));
    out+=static_cast<char>(0x80|(cp&63));
}
struct Reader {
    const std::string& s;
    size_t pos=0;
    [[noreturn]] void fail() const {
        throw std::invalid_argument("invalid JSON at byte "+std::to_string(pos));
    }
    char peek() const { return pos<s.size() ? s[pos] : '\0'; }
    bool take(char c) {
        if (peek()!=c) return false;
        ++pos;
        return true;
    }
    void space() {
        while (take(' ') || take('\t') || take('\n') || take('\r')) {}
    }
    unsigned hex() {
        unsigned n=0;
        for (int i=0;i<4;++i) {
            char c=peek();
            n*=16;
            if (c>='0' && c<='9') n+=c-'0';
            else if (c>='a' && c<='f') n+=c-'a'+10;
            else if (c>='A' && c<='F') n+=c-'A'+10;
            else fail();
            ++pos;
        }
        return n;
    }
    std::string string() {
        if (!take('"')) fail();
        std::string out;
        while (!take('"')) {
            auto c=static_cast<unsigned char>(peek());
            if (c<32) fail();
            if (c>=128) { utf8(out,s,pos); continue; }
            ++pos;
            if (c!='\\') { out+=static_cast<char>(c); continue; }
            if (pos>=s.size()) fail();
            char escape=s[pos++];
            switch (escape) {
            case '"': case '\\': case '/': out+=escape; break;
            case 'b': out+='\b'; break;
            case 'f': out+='\f'; break;
            case 'n': out+='\n'; break;
            case 'r': out+='\r'; break;
            case 't': out+='\t'; break;
            case 'u': {
                auto cp=hex();
                if (cp>=0xd800 && cp<0xdc00) {
                    if (!take('\\') || !take('u')) fail();
                    auto low=hex();
                    if (low<0xdc00 || low>=0xe000) fail();
                    cp=0x10000+((cp-0xd800)<<10)+low-0xdc00;
                } else if (cp>=0xdc00 && cp<0xe000) fail();
                scalar(out,cp);
                break;
            }
            default: fail();
            }
        }
        return out;
    }
    void digits() {
        auto start=pos;
        while (peek()>='0' && peek()<='9') ++pos;
        if (start==pos) fail();
    }
    Value number() {
        auto start=pos;
        bool negative=take('-');
        if (!take('0')) digits();
        bool real=take('.');
        if (real) digits();
        if (take('e') || take('E')) {
            real=true;
            if (!take('-')) take('+');
            digits();
        }
        auto first=s.data()+start, last=s.data()+pos;
        if (!real && negative) {
            int64_t i;
            auto r=std::from_chars(first,last,i);
            if (r.ec==std::errc{} && r.ptr==last) return i;
        } else if (!real) {
            uint64_t u;
            auto r=std::from_chars(first,last,u);
            if (r.ec==std::errc{} && r.ptr==last) return u;
        }
        double d;
#ifdef __APPLE__
        // Apple's libc++ may omit floating-point from_chars. The grammar was
        // validated above. Use a private C locale without changing other threads.
        auto locale=newlocale(LC_NUMERIC_MASK,"C",nullptr);
        if (!locale) throw std::runtime_error("cannot create numeric locale");
        char* end=nullptr;
        errno=0;
        d=strtod_l(first,&end,locale);
        bool underflow=errno==ERANGE && d==0;
        freelocale(locale);
        if (end!=last || underflow || !std::isfinite(d)) fail();
#else
        auto r=std::from_chars(first,last,d);
        if (r.ec!=std::errc{} || r.ptr!=last || !std::isfinite(d)) fail();
#endif
        return d;
    }
    Value read(unsigned depth) {
        if (depth>max_depth) fail();
        space();
        if (take('{')) {
            auto obj=Value::object();
            space();
            if (!take('}')) {
                do {
                    space();
                    auto key=string();
                    space();
                    if (!take(':')) fail();
                    obj[key]=read(depth+1);
                    space();
                } while (take(','));
                if (!take('}')) fail();
            }
            return obj;
        }
        if (take('[')) {
            auto array=Value::array();
            space();
            if (!take(']')) {
                do { array.push_back(read(depth+1)); space(); } while (take(','));
                if (!take(']')) fail();
            }
            return array;
        }
        if (peek()=='"') return string();
        if (s.compare(pos,4,"true")==0) { pos+=4; return true; }
        if (s.compare(pos,5,"false")==0) { pos+=5; return false; }
        if (s.compare(pos,4,"null")==0) { pos+=4; return nullptr; }
        return number();
    }
};
} // namespace

Value Value::parse(const std::string& text) {
    Reader reader{text};
    if (text.starts_with("\xef\xbb\xbf")) reader.pos=3;
    auto value=reader.read(0);
    reader.space();
    if (reader.pos!=text.size()) reader.fail();
    return value;
}
Value Value::parse(std::istream& input) {
    std::string text{std::istreambuf_iterator<char>(input),std::istreambuf_iterator<char>()};
    if (input.bad()) throw std::runtime_error("failed to read JSON");
    return parse(text);
}
Value Value::parse(std::istream&& input) { return parse(input); }
const Value& Value::pointer(const std::string& path) const {
    auto node=this;
    size_t pos=0;
    while (pos<path.size()) {
        if (path[pos++]!='/') throw std::out_of_range("invalid JSON pointer");
        std::string key;
        while (pos<path.size() && path[pos]!='/') {
            auto c=path[pos++];
            if (c=='~') {
                if (pos>=path.size() || (path[pos]!='0' && path[pos]!='1'))
                    throw std::out_of_range("invalid JSON pointer escape");
                c=path[pos++]=='1' ? '/' : '~';
            }
            key+=c;
        }
        if (node->is_array()) {
            size_t i;
            auto end=key.data()+key.size();
            auto r=std::from_chars(key.data(),end,i);
            if (r.ec!=std::errc{} || r.ptr!=end || (key.size()>1 && key[0]=='0'))
                throw std::out_of_range("invalid JSON pointer index");
            node=&node->at(i);
        } else node=&node->at(key);
    }
    return *node;
}

struct JsonWriter {
    int indent;
    bool ordered;
    std::string out;
    void line(unsigned depth) {
        if (indent<0) return;
        out+='\n';
        out.append(depth*indent,' ');
    }
    void quoted(const std::string& s) {
        constexpr char hex[]="0123456789abcdef";
        out+='"';
        for (size_t i=0;i<s.size();) {
            auto c=static_cast<unsigned char>(s[i]);
            if (c>=128) { utf8(out,s,i); continue; }
            ++i;
            switch (c) {
            case '"': case '\\': out+='\\'; out+=static_cast<char>(c); break;
            case '\b': out+="\\b"; break;
            case '\f': out+="\\f"; break;
            case '\n': out+="\\n"; break;
            case '\r': out+="\\r"; break;
            case '\t': out+="\\t"; break;
            default:
                if (c<32) { out+="\\u00"; out+=hex[c>>4]; out+=hex[c&15]; }
                else out+=static_cast<char>(c);
            }
        }
        out+='"';
    }
    void write(const Value& v,unsigned depth) {
        if (depth>max_depth) throw std::invalid_argument("JSON nesting limit");
        switch (v.kind_) {
        case Value::Null: out+="null"; return;
        case Value::Boolean: out+=v.data_.u ? "true" : "false"; return;
        case Value::Signed: out+=std::to_string(v.data_.i); return;
        case Value::Unsigned: out+=std::to_string(v.data_.u); return;
        case Value::Text: quoted(v.text()); return;
        case Value::Real: {
            char buf[64];
            auto r=std::to_chars(buf,buf+sizeof(buf),v.data_.real);
            if (r.ec!=std::errc{} || !std::isfinite(v.data_.real))
                throw std::invalid_argument("invalid JSON number");
            auto start=out.size();
            out.append(buf,r.ptr);
            if (out.find_first_of(".eE",start)==out.npos) out+=".0";
            return;
        }
        case Value::Live: throw std::invalid_argument("live view requires an in-process call");
        case Value::Buffer: throw std::invalid_argument("shared buffer requires an in-process call");
        case Value::Reference: throw std::invalid_argument("cannot serialize a live reference as JSON");
        case Value::Tagged: write(*v.data_.tag,depth+1); return;
        case Value::List: case Value::Record: break;
        }
        out+=v.is_object() ? '{' : '[';
        size_t count=0;
        auto entry=[&](const std::string& key,const Value& item) {
            if (count++) out+=',';
            line(depth+1);
            if (v.is_object()) { quoted(key); out+=indent<0 ? ":" : ": "; }
            write(item,depth+1);
        };
        if (v.is_array()) for (auto& item : v) entry("",item);
        else if (ordered) for (auto& key : v.data_.fields->order) entry(key,v.at(key));
        else for (auto& [key,item] : v.items()) entry(key,item);
        if (count) line(depth);
        out+=v.is_object() ? '}' : ']';
    }
};
std::string Value::dump(int indent,bool insertion_order) const {
    JsonWriter w{indent,insertion_order,{}};
    w.write(*this,0);
    return std::move(w.out);
}
std::ostream& operator<<(std::ostream& stream,const Value& v) { return stream<<v.dump(); }
} // namespace rutis
