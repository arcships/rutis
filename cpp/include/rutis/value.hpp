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
using Names = std::set<std::string>;

// Concrete value with deep copies. Protocol handles cannot be constructed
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
    static Value parse(const std::string&);
    static Value parse(std::istream&);
    static Value parse(std::istream&&);
    std::string dump(int indent=-1, bool insertion_order=false) const;
    const Value& pointer(const std::string& path) const;
    const char* type_name() const;
    bool is_null() const { return kind_==Null; }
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
    friend struct JsonWriter;
    struct Fields;
    enum Kind { Null, Boolean, Signed, Unsigned, Real, Text, List, Record, Reference, Tagged };
    Kind kind_ = Null;
    union Payload {
        int64_t i;
        uint64_t u;
        double real;
        std::string* text;
        Array* array;
        Fields* fields;
        Value* tag;
    } data_{};
    static Value reference(uint64_t);
    static Value tagged(const Value&);
    const Value* member(const std::string&) const;
    Array& elements();
    const Array& elements() const;
};

template<> std::string Value::get<std::string>() const;
template<> bool Value::get<bool>() const;
template<> int Value::get<int>() const;
template<> uint64_t Value::get<uint64_t>() const;
template<> double Value::get<double>() const;
template<> Names Value::get<Names>() const;
template<> std::vector<std::string> Value::get<std::vector<std::string>>() const;
std::ostream& operator<<(std::ostream&,const Value&);
using Json = Value;
} // namespace rutis
