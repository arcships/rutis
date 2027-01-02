#include <rutis/value.hpp>
#include <iostream>
#include <stdexcept>
#include <limits>
using namespace rutis;

namespace {
void check(bool ok,const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}
void reject(const std::string& text) {
    try { Value::parse(text); }
    catch (const std::invalid_argument&) { return; }
    throw std::runtime_error("accepted invalid JSON: "+text);
}
void test() {
    auto data=Value::parse(R"({"z":[true,false,null,0,-9,2.5e1],"a":{"~p/q":"\u4f60\u597d\ud83d\ude04\u0000"}})");
    check(data.pointer("/z/5")==25 && data.pointer("/z/3")!=false,"number or bool");
    check(data.pointer("/a/~0p~1q").text()==std::string("\xe4\xbd\xa0\xe5\xa5\xbd\xf0\x9f\x98\x84\0",11),"UTF-8");
    check(data.dump().starts_with("{\"a\"") && data.dump(-1,true).starts_with("{\"z\""),"key order");
    check(Value::parse(data.dump(2))==data,"round trip");
    auto copy=data;
    copy["a"]["~p/q"]="other";
    check(copy!=data,"copies must be independent");
    copy=copy.at("z");
    check(copy.at(1)==false,"assignment from child");
    copy.erase(copy.begin());
    check(copy.size()==5 && copy.at(1).is_null(),"erase");
    check(Value::parse("18446744073709551615").get<uint64_t>()==std::numeric_limits<uint64_t>::max(),"max uint64");
    check(Value::parse("-9223372036854775808").dump()=="-9223372036854775808","min int64");
    check(Value::parse("9007199254740992")!=Value::parse("9007199254740993"),"exact integers");
    check(Value::parse("9007199254740993")>Value::parse("9007199254740992.0"),"mixed number precision");
    check(Value::parse("[-1.25e-1,0.25]").at(0)==Value(-0.125),"decimal exponent");
    check(Value::parse("5e-324")==Value(std::numeric_limits<double>::denorm_min()),"subnormal");
    check(Value(-1.25)<Value(-1) && Value(0)<Value(0.1),"mixed number comparison");
    check(Value::parse(R"({"id":42,"type":"reference"})").is_object(),"opaque token collision");
    for (auto s : {""," ","01","-","-.3","0.","1e","1e4000","1e-4000","[1,]","{} x","{1:2}","[",
                   "null0","\"unclosed","\"\n\"","\"\\x40\"","\"\\ud800\"","\"\\udc00\"",
                   "\"\xc0\x80\"","\"\xe0\x80\x80\"","\"\xed\xa0\x80\"","\"\xf4\x90\x80\x80\""})
        reject(s);
    reject(std::string(270,'[')+std::string(270,']'));
}
} // namespace
int main() {
    try { test(); }
    catch (const std::exception& e) { std::cerr<<e.what()<<'\n'; return 1; }
}
