#pragma once
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <iosfwd>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace rutis {
namespace detail { struct BufferAccess; struct LiveAccess; }
using Names = std::set<std::string>;

// Data values copy deeply except shared byte views and live in-process handles. Protocol handles cannot be constructed
// by parsing JSON, even when an object resembles a wire reference.
class Value {
public:
    using Array = std::vector<Value>;
    using Object = std::map<std::string, Value>;
    Value() noexcept = default;
    Value(std::nullptr_t) noexcept {}
    Value(bool);
    Value(int);
    Value(unsigned int);
    Value(long);
    Value(unsigned long);
    Value(long long);
    Value(unsigned long long);
    Value(double);
    Value(const char*);
    Value(std::string);
    // Rvalues donate the allocation. An lvalue makes an independent snapshot.
    Value(std::vector<uint8_t> bytes);
    Value(std::vector<std::byte> bytes);
    Value(std::initializer_list<Value>);
    Value(const Names&);
    Value(const std::vector<std::string>&);
    Value(const std::map<std::string,std::string>&);
    Value(const Value&);
    Value(Value&&) noexcept;
    Value& operator=(Value) noexcept;
    ~Value();

    static Value array(std::initializer_list<Value> values = {});
    static Value object();
    // Fixed-size, mutable storage for trusted in-process calls. Copies and
    // slices retain the allocation. Callers must synchronize concurrent writes.
    static Value buffer(size_t bytes);
    // Protocol 5 text scalars, ordered map pairs, or set elements. Neither a
    // parsed object nor a tag can manufacture a live reference.
    static Value typed(std::string tag,Value payload);
    std::string type_tag() const;
    const Value& payload() const;
    bool is_live() const { return kind_==Live; }
    bool is_buffer() const { return kind_==Buffer; }
    uint8_t* buffer_data() const;
    Value slice(size_t offset,size_t length) const;
    static Value parse(const std::string&);
    static Value parse(std::istream&);
    static Value parse(std::istream&&);
    std::string dump(int indent=-1, bool insertion_order=false) const;
    const Value& pointer(const std::string& path) const;
    const char* type_name() const;
    bool is_null() const { return kind_==Null; }
    bool is_bool() const { return kind_==Boolean; }
    bool is_unsigned() const { return kind_==Unsigned; }
    bool is_object() const { return kind_==Record; }
    bool is_array() const { return kind_==List; }
    bool is_string() const { return kind_==Text; }
    bool is_number_integer() const { return kind_==Signed || kind_==Unsigned; }
    bool is_number_float() const { return kind_==Real; }
    bool is_number() const { return is_number_integer() || is_number_float(); }
    bool is_binary() const { return kind_==Reference || kind_==Tagged; }

    size_t size() const;
    bool empty() const { return size()==0; }
    bool contains(const std::string&) const;
    Value& operator[](const std::string& key);
    Value& at(const std::string&);
    const Value& at(const std::string&) const;
    Value& at(size_t);
    const Value& at(size_t) const;
    const std::string& text() const;
    const Object& items() const;
    Object& items();
    Array::iterator begin();
    Array::iterator end();
    Array::const_iterator begin() const;
    Array::const_iterator end() const;
    void push_back(Value);
    void erase(const std::string&);
    void erase(Array::iterator);

    template<class T> T get() const;
    Value value(const std::string&,Value fallback) const;
    std::string value(const std::string&,const char* fallback) const;
    bool value(const std::string&,bool fallback) const;
    Names value(const std::string&,Names fallback) const;
    bool operator==(const Value&) const;
    bool operator<(const Value&) const;
    bool operator>(const Value& b) const { return b < *this; }

private:
    friend class References;
    friend struct detail::BufferAccess;
    friend struct detail::LiveAccess;
    friend struct JsonWriter;
    struct Fields;
    struct View;
    struct Handle;
    enum Kind { Null, Boolean, Signed, Unsigned, Real, Text, List, Record, Reference, Tagged, Buffer, Live };
    Kind kind_ = Null;
    // Internal call envelope hint, never serialized or propagated to children.
    bool adaptive_reply_=false;
    union Payload {
        int64_t i;
        uint64_t u;
        double real;
        std::string* text;
        Array* array;
        Fields* fields;
        Value* tag;
        View* view;
        Handle* live;
    } data_{};
    static Value reference(uint64_t);
    const Value* member(const std::string&) const;
    Array& elements();
    const Array& elements() const;
};

template<> std::string Value::get<std::string>() const;
template<> bool Value::get<bool>() const;
template<> int Value::get<int>() const;
template<> int64_t Value::get<int64_t>() const;
template<> uint64_t Value::get<uint64_t>() const;
template<> double Value::get<double>() const;
template<> Names Value::get<Names>() const;
template<> std::vector<std::string> Value::get<std::vector<std::string>>() const;
std::ostream& operator<<(std::ostream&,const Value&);
using Json = Value;
} // namespace rutis
