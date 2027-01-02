#include "value_data.hpp"
#include "shared_bytes.hpp"
#include "live.hpp"
#include <algorithm>
#include <cmath>
#include <limits>
#include <memory>
#include <stdexcept>
#include <utility>

namespace rutis {
struct Value::Handle { std::shared_ptr<detail::LivePayload> ptr; };
Value detail::LiveAccess::wrap(std::shared_ptr<LivePayload> ptr) {
    if (!ptr) throw std::invalid_argument("empty live handle");
    Value v;
    v.data_.live=new Value::Handle{std::move(ptr)};
    v.kind_=Value::Live;
    return v;
}
std::shared_ptr<detail::LivePayload> detail::LiveAccess::get(const Value& v) {
    if (!v.is_live()) throw std::invalid_argument("expected live handle");
    return v.data_.live->ptr;
}
struct Value::View {
    std::shared_ptr<void> storage;
    uint8_t* address;
    size_t length;
    std::shared_ptr<detail::BufferOrigin> origin;
};
Value detail::BufferAccess::wrap(std::shared_ptr<void> lease,uint8_t* address,size_t length,
                                 std::shared_ptr<BufferOrigin> origin) {
    if (!lease || !address) throw std::invalid_argument("missing buffer owner");
    Value v;
    v.data_.view=new Value::View{std::move(lease),address,length,std::move(origin)};
    v.kind_=Value::Buffer;
    return v;
}
void detail::BufferAccess::watch(const Value& v,const std::weak_ptr<BufferConsumer>& consumer) {
    if (v.is_buffer() && v.data_.view->origin) v.data_.view->origin->watch(consumer);
}
Value::Value(std::vector<uint8_t> bytes) {
    auto n=bytes.size();
    if (!n) bytes.push_back(0);
    auto storage=std::make_shared<std::vector<uint8_t>>(std::move(bytes));
    data_.view=new View{storage,storage->data(),n,{}};
    kind_=Buffer;
}
Value::Value(std::vector<std::byte> bytes) {
    auto n=bytes.size();
    if (!n) bytes.push_back(std::byte{});
    auto storage=std::make_shared<std::vector<std::byte>>(std::move(bytes));
    data_.view=new View{storage,reinterpret_cast<uint8_t*>(storage->data()),n,{}};
    kind_=Buffer;
}
Value Value::buffer(size_t bytes) { return Value(std::vector<uint8_t>(bytes)); }
uint8_t* Value::buffer_data() const {
    if (!is_buffer()) throw std::invalid_argument("expected shared buffer");
    return data_.view->address;
}
Value Value::slice(size_t offset,size_t length) const {
    if (!is_buffer() || offset>size() || length>size()-offset)
        throw std::out_of_range("invalid shared buffer slice");
    return detail::BufferAccess::wrap(data_.view->storage,buffer_data()+offset,length,data_.view->origin);
}
Value::Value(bool n) : kind_(Boolean) { data_.u=n; }
Value::Value(int n) : kind_(Signed) { data_.i=n; }
Value::Value(unsigned n) : kind_(Unsigned) { data_.u=n; }
Value::Value(long n) : kind_(Signed) { data_.i=n; }
Value::Value(unsigned long n) : kind_(Unsigned) { data_.u=n; }
Value::Value(long long n) : kind_(Signed) { data_.i=n; }
Value::Value(unsigned long long n) : kind_(Unsigned) { data_.u=n; }
Value::Value(double n) : kind_(Real) {
    if (!std::isfinite(n)) throw std::invalid_argument("invalid JSON number");
    data_.real=n;
}
Value::Value(const char* s) : Value(std::string(s)) {}
Value::Value(std::string s) : kind_(Text) { data_.text=new std::string(std::move(s)); }

Value::Value(const Value& other) : kind_(other.kind_),adaptive_reply_(other.adaptive_reply_) {
    switch (kind_) {
    case Text: data_.text=new std::string(*other.data_.text); break;
    case List: data_.array=new Array(*other.data_.array); break;
    case Record: data_.fields=new Fields(*other.data_.fields); break;
    case Tagged: data_.tag=new Value(*other.data_.tag); break;
    case Live: data_.live=new Handle(*other.data_.live); break;
    case Buffer: data_.view=new View(*other.data_.view); break;
    default: data_=other.data_;
    }
}
Value::Value(Value&& other) noexcept : kind_(other.kind_),adaptive_reply_(other.adaptive_reply_),data_(other.data_) {
    other.kind_=Null;
    other.adaptive_reply_=false;
    other.data_.u=0;
}
Value& Value::operator=(Value other) noexcept {
    std::swap(kind_,other.kind_);
    std::swap(adaptive_reply_,other.adaptive_reply_);
    std::swap(data_,other.data_);
    return *this;
}
Value::~Value() {
    switch (kind_) {
    case Text: delete data_.text; break;
    case List: delete data_.array; break;
    case Record: delete data_.fields; break;
    case Tagged: delete data_.tag; break;
    case Live: delete data_.live; break;
    case Buffer: delete data_.view; break;
    default: break;
    }
}
Value Value::object() {
    Value v;
    v.data_.fields=new Fields();
    v.kind_=Record;
    return v;
}
Value Value::array(std::initializer_list<Value> init) {
    Value v;
    v.data_.array=new Array(init);
    v.kind_=List;
    return v;
}
Value Value::reference(uint64_t id) {
    Value v;
    v.kind_=Reference;
    v.data_.u=id;
    return v;
}
Value::Value(std::initializer_list<Value> init) : Value() {
    for (const auto& v : init) {
        if (!v.is_array() || v.size()!=2 || !v.at(0).is_string()) {
            *this=array(init);
            return;
        }
    }
    *this=object();
    for (const auto& pair : init) (*this)[pair.at(0).text()]=pair.at(1);
}
Value::Value(const std::vector<std::string>& list) : Value(array()) {
    for (auto& s : list) push_back(s);
}
Value::Value(const Names& list) : Value(array()) {
    for (auto& s : list) push_back(s);
}
Value::Value(const std::map<std::string,std::string>& map) : Value(object()) {
    for (auto& [k,v] : map) (*this)[k]=v;
}
const char* Value::type_name() const {
    switch (kind_) {
    case Null: return "null";
    case Boolean: return "boolean";
    case Text: return "string";
    case List: return "array";
    case Record: return "object";
    case Reference: case Tagged: return "binary";
    case Live: return "live";
    case Buffer: return "buffer";
    default: return "number";
    }
}
size_t Value::size() const {
    if (is_buffer()) return data_.view->length;
    if (is_array()) return data_.array->size();
    if (is_object()) return data_.fields->values.size();
    return is_null() ? 0 : 1;
}
const Value* Value::member(const std::string& key) const {
    if (!is_object()) return nullptr;
    auto& values=data_.fields->values;
    auto it=values.find(key);
    return it==values.end() ? nullptr : &it->second;
}
bool Value::contains(const std::string& key) const { return member(key)!=nullptr; }
Value& Value::operator[](const std::string& key) {
    if (is_null()) *this=object();
    auto [it,added]=items().try_emplace(key);
    if (added) data_.fields->order.push_back(key);
    return it->second;
}
const Value& Value::at(const std::string& key) const {
    if (auto p=member(key)) return *p;
    throw std::out_of_range("missing field: "+key);
}
Value& Value::at(const std::string& key) {
    return const_cast<Value&>(static_cast<const Value&>(*this).at(key));
}
const Value& Value::at(size_t i) const { return elements().at(i); }
Value& Value::at(size_t i) { return elements().at(i); }
const Value::Object& Value::items() const {
    static const Object empty;
    if (is_null()) return empty;
    if (!is_object()) throw std::invalid_argument("expected object");
    return data_.fields->values;
}
Value::Object& Value::items() {
    if (!is_object()) throw std::invalid_argument("expected object");
    return data_.fields->values;
}
const Value::Array& Value::elements() const {
    if (!is_array()) throw std::invalid_argument("expected array");
    return *data_.array;
}
Value::Array& Value::elements() {
    if (!is_array()) throw std::invalid_argument("expected array");
    return *data_.array;
}
Value::Array::iterator Value::begin() { return elements().begin(); }
Value::Array::iterator Value::end() { return elements().end(); }
Value::Array::const_iterator Value::begin() const { return elements().begin(); }
Value::Array::const_iterator Value::end() const { return elements().end(); }
void Value::push_back(Value v) {
    if (is_null()) *this=array();
    elements().push_back(std::move(v));
}
void Value::erase(Array::iterator pos) { elements().erase(pos); }
void Value::erase(const std::string& key) {
    if (items().erase(key)) std::erase(data_.fields->order,key);
}
const std::string& Value::text() const {
    if (!is_string()) throw std::invalid_argument("expected string");
    return *data_.text;
}
template<> std::string Value::get<std::string>() const { return text(); }
template<> bool Value::get<bool>() const {
    if (kind_!=Boolean) throw std::invalid_argument("expected boolean");
    return data_.u!=0;
}
template<> int Value::get<int>() const {
    if (kind_==Unsigned && data_.u<=std::numeric_limits<int>::max()) return static_cast<int>(data_.u);
    if (kind_==Signed && data_.i>=std::numeric_limits<int>::min() && data_.i<=std::numeric_limits<int>::max())
        return static_cast<int>(data_.i);
    throw std::invalid_argument("expected int");
}
template<> int64_t Value::get<int64_t>() const {
    if (kind_==Signed) return data_.i;
    if (kind_==Unsigned && data_.u<=uint64_t(std::numeric_limits<int64_t>::max()))
        return static_cast<int64_t>(data_.u);
    throw std::invalid_argument("expected signed integer");
}
template<> uint64_t Value::get<uint64_t>() const {
    if (kind_==Unsigned) return data_.u;
    if (kind_==Signed && data_.i>=0) return static_cast<uint64_t>(data_.i);
    throw std::invalid_argument("expected unsigned integer");
}
template<> double Value::get<double>() const {
    if (kind_==Real) return data_.real;
    if (kind_==Signed) return static_cast<double>(data_.i);
    if (kind_==Unsigned) return static_cast<double>(data_.u);
    throw std::invalid_argument("expected number");
}
template<> Names Value::get<Names>() const {
    Names names;
    for (auto& v : elements()) names.insert(v.text());
    return names;
}
template<> std::vector<std::string> Value::get<std::vector<std::string>>() const {
    std::vector<std::string> strings;
    for (auto& v : elements()) strings.push_back(v.text());
    return strings;
}
Value Value::value(const std::string& key,Value fallback) const {
    if (auto v=member(key)) return *v;
    return fallback;
}
std::string Value::value(const std::string& key,const char* fallback) const {
    if (auto v=member(key)) return v->text();
    return fallback;
}
bool Value::value(const std::string& key,bool fallback) const {
    if (auto v=member(key)) return v->get<bool>();
    return fallback;
}
Names Value::value(const std::string& key,Names fallback) const {
    if (auto v=member(key)) return v->get<Names>();
    return fallback;
}
bool Value::operator<(const Value& b) const {
    if (!is_number() || !b.is_number()) throw std::invalid_argument("numeric comparison requires numbers");
    if (kind_==Real && b.kind_==Real) return data_.real<b.data_.real;
    if (kind_==Real || b.kind_==Real) {
        // Casting the integer to double would equate distinct IDs above 2^53.
        auto d=kind_==Real ? data_.real : b.data_.real;
        auto& integer=kind_==Real ? b : *this;
        if (d < -0x1p63) return kind_==Real;
        if (d >= 0x1p64) return kind_!=Real;
        Value whole=d<0 ? Value(static_cast<int64_t>(d)) : Value(static_cast<uint64_t>(d));
        if (kind_==Real) return whole<integer || (whole==integer && d<std::trunc(d));
        return integer<whole || (whole==integer && d>std::trunc(d));
    }
    if (kind_==Signed && data_.i<0) return b.kind_!=Signed || data_.i<b.data_.i;
    if (b.kind_==Signed && b.data_.i<0) return false;
    return get<uint64_t>() < b.get<uint64_t>();
}
bool Value::operator==(const Value& b) const {
    if (is_number() && b.is_number()) return !(*this<b) && !(b<*this);
    if (kind_!=b.kind_) return false;
    switch (kind_) {
    case Null: return true;
    case Text: return text()==b.text();
    case List: return elements()==b.elements();
    case Record: return items()==b.items();
    case Tagged: return *data_.tag==*b.data_.tag;
    case Live: return data_.live->ptr==b.data_.live->ptr;
    case Buffer: return buffer_data()==b.buffer_data() && size()==b.size();
    default: return data_.u==b.data_.u;
    }
}
} // namespace rutis
