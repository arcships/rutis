#include <rutis/value.hpp>
#include <cmath>
#include <stdexcept>
#include <string_view>

namespace rutis {
namespace {
using Text=std::string_view;
bool digits(Text s) {return !s.empty() && s.find_first_not_of("0123456789")==Text::npos;}
int number(Text v) {
    if (!digits(v)) return -1;
    int n=0;
    for (char c : v) n=n*10+(c-'0');
    return n;
}
bool date(Text s) {
    if (s.size()!=10 || s[4]!='-' || s[7]!='-') return false;
    auto y=number(s.substr(0,4)),m=number(s.substr(5,2)),d=number(s.substr(8,2));
    if (y<1 || m<1 || m>12 || d<1) return false;
    static constexpr int days[]={0,31,28,31,30,31,30,31,31,30,31,30,31};
    return d<=days[m]+int(m==2 && y%4==0 && (y%100!=0 || y%400==0));
}
bool time_of_day(Text s) {
    if (s.size()<8 || s[2]!=':' || s[5]!=':') return false;
    auto h=number(s.substr(0,2)),m=number(s.substr(3,2)),sec=number(s.substr(6,2));
    return h>=0 && h<=23 && m>=0 && m<=59 && sec>=0 && sec<=59 &&
        (s.size()==8 || (s[8]=='.' && s.size()<=18 && digits(s.substr(9))));
}
bool base64(Text s) {
    if (s.empty()) return true;
    if (s.size()%4) return false;
    unsigned pad=0;
    if (s.back()=='=') {s.remove_suffix(1); ++pad;}
    if (s.back()=='=') {s.remove_suffix(1); ++pad;}
    int last=0;
    for (auto c : s) {
        if (c>='a' && c<='z') last=c-'a'+26;
        else if (c>='A' && c<='Z') last=c-'A';
        else if (c>='0' && c<='9') last=c-'0'+52;
        else if (c=='+') last=62;
        else if (c=='/') last=63;
        else return false;
    }
    return (last & (pad==2 ? 15 : pad==1 ? 3 : 0))==0;
}
bool scalar(const std::string& tag,Text text) {
    if (tag=="bytes") return base64(text);
    if (tag=="date") return date(text);
    if (tag=="time") return time_of_day(text);
    if (tag=="instant" || tag=="datetime") {
        if (tag=="instant") {
            if (text.empty() || text.back()!='Z') return false;
            text.remove_suffix(1);
        }
        return text.size()>=19 && text[10]=='T' && date(text.substr(0,10)) && time_of_day(text.substr(11));
    }
    if (tag=="uuid") {
        if (text.size()!=36) return false;
        for (size_t i=0;i<36;++i) {
            char c=text[i];
            if (i==8 || i==13 || i==18 || i==23) {if (c!='-') return false;}
            else if ((c<'0' || c>'9') && (c<'a' || c>'f')) return false;
        }
        return true;
    }
    if (tag!="decimal" && tag!="bigint") return false;
    if (tag=="bigint" && text=="-0") return false;
    if (text.starts_with("-")) text.remove_prefix(1);
    auto dot=text.find('.');
    auto whole=text.substr(0,dot);
    if (!digits(whole) || (whole.size()>1 && whole.front()=='0')) return false;
    if (dot==Text::npos) return text.size()<=4300;
    return tag=="decimal" && digits(text.substr(dot+1)) && text.size()<=4301;
}
void keys(const Value& items,bool map) {
    if (!items.is_array()) throw std::invalid_argument("expected ordered map or set entries");
    std::set<double> numbers;
    Names seen;
    std::string kind=map?"map key":"set element";
    for (auto& item : items) {
        if (map && (!item.is_array() || item.size()!=2)) throw std::invalid_argument("expected [key,value] map entry");
        auto& key=map ? item.at(0) : item;
        bool unique=false;
        if (key.is_string()) unique=seen.insert("s:"+key.text()).second;
        else if (key.is_bool()) unique=seen.insert(key.get<bool>() ? "b:true" : "b:false").second;
        else if (key.is_number()) {
            auto v=key.get<double>();
            if (!std::isfinite(v) || std::abs(v)>9007199254740991.0)
                throw std::invalid_argument("unsafe "+kind+", use bigint");
            unique=numbers.insert(v).second;
        } else {
            auto tag=key.type_tag();
            if (tag.empty() || tag=="bytes" || tag=="instant" || tag=="set" || tag=="map")
                throw std::invalid_argument("invalid "+kind);
            auto s=key.payload().text();
            if ((tag=="time" || tag=="datetime") && s.find('.')!=s.npos) {
                while (s.back()=='0') s.pop_back();
                if (s.back()=='.') s.pop_back();
            }
            unique=seen.insert(tag+":"+s).second;
        }
        if (!unique) throw std::invalid_argument("duplicate "+kind);
    }
}
} // namespace
Value Value::typed(std::string tag,Value payload) {
    if (tag=="map" || tag=="set") keys(payload,tag=="map");
    else if (!payload.is_string() || !scalar(tag,payload.text()))
        throw std::invalid_argument("invalid tagged value: "+tag);
    auto encoded=Value::object();
    encoded["type"]=std::move(tag);
    encoded["value"]=std::move(payload);
    Value v;
    v.data_.tag=new Value(std::move(encoded));
    v.kind_=Tagged;
    return v;
}
std::string Value::type_tag() const {return kind_==Tagged ? data_.tag->at("type").text() : std::string();}
const Value& Value::payload() const {
    if (kind_!=Tagged) throw std::invalid_argument("expected a tagged value");
    return data_.tag->at("value");
}
} // namespace rutis
