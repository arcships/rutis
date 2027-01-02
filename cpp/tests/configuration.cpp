#include <rutis/host.hpp>
#include <fstream>
#include <iostream>
#include <sstream>

using namespace rutis;
namespace fs=std::filesystem;
namespace {
void require(bool ok,const std::string& message) {
    if (!ok) throw std::runtime_error(message);
}
std::string bytes(const fs::path& f) {
    std::ostringstream s;
    s<<std::ifstream(f,std::ios::binary).rdbuf();
    return s.str();
}
void admission(const fs::path& root,const std::string& python,const fs::path& cases) {
    auto fixtures=Json::parse(std::ifstream(cases));
    auto file=root/"rutis.json";
    std::ofstream(root/"probe.py")<<fixtures.at("fixture").text();
    int count=0;
    for (auto& test : fixtures.at("config")) {
        auto name=test.at("case").text();
        auto doc=test.at("input");
        if (doc.contains("runtimes") && doc.at("runtimes").contains("py")) {
            auto& py=doc.at("runtimes").at("py");
            if (py.contains("python")) py["python"]=python;
        }
        auto raw=doc.dump();
        std::ofstream(file,std::ios::binary)<<raw;
        Host host;
        bool admitted=false;
        std::string error;
        try {host.load(file); admitted=true;} catch (const std::exception& e) {error=e.what();}
        require(admitted==(test.at("rust")==0),name+": "+error);
        auto state=host.status();
        if (!admitted) require(state.at("runtimes").empty() && state.at("rows").empty(),name+": partial load");
        else {
            Names rows;
            for (auto& row : doc.at("rows")) if (row.contains("id") && !row.value("disabled",false))
                rows.insert(row.at("id").text());
            require(state.at("rows").size()==rows.size(),name+": wrong active rows");
            for (auto& id : rows) require(state.at("rows").contains(id),name+": missing "+id);
            if (name=="configured") require(host.call("probe","read").at("n")==17,"wrong config");
        }
        require(bytes(file)==raw,"load mutated "+name);
        host.shutdown();
        ++count;
    }
    require(count==23,"configuration fixtures missing");
    std::cout<<"PASS embedding admission "<<count<<'\n';
}
void batch(const fs::path& dir) {
    auto layer=dir/"base.json",patch=dir/"patch.json",file=dir/"project.json";
    std::string original=R"({"rows":[{"id":"base","name":"test:base","config":"v0"}]})";
    std::string changes=R"([{"id":"base","name":"test:base","config":"v1"}])";
    std::string editable=R"({"rows":[{"id":"left","group":true,"config":[]},{"id":"right","group":true,"config":[]}]})";
    std::ofstream(layer)<<original;
    std::ofstream(patch)<<changes;
    std::ofstream(file)<<editable;
    int started=0;
    RuntimeRegistry registry;
    registry.add("test",[&](const std::string& entry,const Json&,const fs::path&){
        return RuntimePlan{entry,{},{},[&,entry]{
            return NativeModule{Json{{"provides",{{entry,{{"read","sync"}}}}}},[&,entry](Context ctx,const Json& config){
                ++started;
                if (config=="fail") throw std::runtime_error("candidate refused");
                ctx.provide(entry,{{{"read","sync"}},[config](auto&,auto&){return config;}});
            }};
        }};
    },[](const Json& v){if (v.contains("bad")) throw std::runtime_error("test.bad");});
    Host host({},registry);
    host.enable_config_edits(true);
    host.load_layers({layer,patch},file);
    auto origins=host.inspect().at("origins");
    require(origins.at(0).at("editable")==false && origins.at(0).at("overridden").at("config")==1 &&
            origins.at(1).at("editable")==true,"layer origins");
    auto apply=[&](const std::string& changes){return host.call("rutis/loader","batch",Json::array({Json::parse(changes)}));};
    auto reject=[&](const std::string& change,const std::string& text) {
        auto old=bytes(file);
        auto rows=host.status().at("rows");
        std::string error;
        try {apply(change);} catch (const std::exception& e) {error=e.what();}
        require(error.find(text)!=std::string::npos,"wrong batch rejection: "+error);
        require(bytes(file)==old && host.status().at("rows")==rows && host.call("base","read")=="v1","partial edit");
    };
    reject(R"([{"method":"create","args":[{"id":"tmp","name":"test:p"}]},{"method":"remove","args":["base"]}])","no such editable");
    reject(R"([{"method":"create","args":[{"id":"tmp","name":"test:p"}]},{"method":"move_to","args":["tmp","right",10]}])","invalid row position");
    require(started==1,"partial batch activated");
    auto created=apply(R"([
        {"method":"create","args":[{"id":"one","name":"test:item","config":"first"},"left"]},
        {"method":"move_to","args":["one","right",0]},
        {"method":"rename_module","args":["one","test:record"]},
        {"method":"set_isolate","args":["one",{"other":true}]},
        {"method":"set_inject","args":["one",["base"]]},
        {"method":"set_disabled","args":["one",true]},
        {"method":"set_disabled","args":["one",false]},
        {"method":"update","args":["one","new"]}])");
    require(created.at(0)=="one" && started==2 && host.call("record","read")=="new","batch ran intermediate state");
    reject(R"([{"method":"update","args":["one","fail"]}])","candidate refused");
    require(host.call("record","read")=="new","old instance lost");
    reject(R"([{"method":"update","args":["one",{"__jsExpr":"secret"}]}])","requires a registered evaluator");
    std::ofstream(patch)<<"[]";
    reject(R"([{"method":"remove","args":["one"]}])","read-only configuration changed");
    std::ofstream(patch)<<changes;
    host.shutdown();
    Host fresh({},registry);
    fresh.enable_config_edits(true);
    fresh.load_layers({layer,patch},file);
    require(fresh.call("record","read")=="new","restart lost edits");
    fresh.call("rutis/loader","remove",Json::array({"one"}));
    require(Json::parse(bytes(file))==Json::parse(editable) && bytes(layer)==original && bytes(patch)==changes,"layer changed");
    std::ofstream(file)<<R"({"runtimes":{"test":{"bad":1}},"rows":[]})";
    std::string error;
    try {fresh.check(file);} catch (const std::exception& e) {error=e.what();}
    require(error.find("test.bad")!=std::string::npos,"custom runtime validator not called");
    fresh.shutdown();
    std::cout<<"PASS atomic batch, config expression, constructor, read-only layers, restart and recovery\n";
}
}
int main(int argc,char** argv) {
    try {
        if (argc!=4) throw std::runtime_error("expected work, python and admission fixtures");
        fs::create_directories(argv[1]);
        admission(argv[1],argv[2],argv[3]);
        batch(argv[1]);
    } catch (const std::exception& e) {std::cerr<<e.what()<<'\n'; return 1;}
}
