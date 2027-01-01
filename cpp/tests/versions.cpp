#include "checked.hpp"
#include <rutis/host.hpp>
#include <fstream>
#include <iostream>

using namespace rutis;
namespace fs=std::filesystem;

void expect(bool ok,const char* message) {
    if (!ok) throw std::runtime_error(message);
}
template<class F> void rejects(F fn,std::string message) {
    try { fn(); }
    catch (const std::exception& e) {
        if (std::string(e.what()).find(message)!=std::string::npos) return;
        throw;
    }
    throw std::runtime_error("expected rejection: " + message);
}

void run(const fs::path& dir, const std::string& python) {
    fs::create_directories(dir);
    auto file=dir/"rutis.json";
    auto code=dir/"marker.py";
    auto sibling=dir/"other.py";
    auto source=[&](std::string tag,std::string action="pass",std::string inject="[]"){
        std::ofstream(code)<<"from rutis import define_plugin\nTAG = '"<<tag<<"'\n"
            "def apply(ctx, config):\n"
            "    class Marker:\n"
            "        n = 0\n"
            "        def tag(self):\n"
            "            self.n += 1\n"
            "            return [TAG, self.n]\n"
            "    ctx.provide('marker', Marker())\n"
            "    "<<action<<"\n"
            "plugin = define_plugin(apply, inject="<<inject<<", provides={'marker': {'tag':'sync'}})\n";
    };
    source("version1");
    std::ofstream(sibling)<<"from rutis import define_plugin\nplugin=define_plugin(lambda ctx, config: None)\n";
    std::ofstream(dir/"reader.py")<<R"(from rutis import define_plugin
def apply(ctx, config):
    marker = ctx.use('marker')
    greeter = ctx.use('greeter')
    class Reader:
        async def read(self): return [greeter.hello(), marker.tag()]
    ctx.provide('reader', Reader())
plugin=define_plugin(apply, inject=['marker','greeter'], provides={'reader':{'read':'async'}})
)";
    Json config={{"runtimes",{{"custom",{{"python",python}}}}},{"rows",Json::array({
        {{"id","reader"},{"name","custom:reader"}},
        {{"id","marker"},{"name","custom:marker"}},
        {{"id","other"},{"name","custom:other"}}
    })}};
    std::ofstream(file)<<config;
    int started=0;
    Plugin greeting{"native","1",{},[&](Context ctx,const Json&) {
        ++started;
        ctx.provide("greeter",{{{"hello","sync"}},[](auto&,auto&){return "hello";}});
    }};
    RuntimeRegistry registry;
    registry.add("custom",registry.at("py"));
    rejects([&]{registry.add("custom",registry.at("py"));},"duplicate runtime");
    rejects([&]{registry.at("missing");},"unknown runtime");
    auto legacy=Host({greeting},registry).check(file).at(0);
    expect(legacy.at("missing").empty() && legacy.at("dynamic")==Json::array({"greeter"}),"legacy native check");
    greeting.provides={{"greeter",{{"hello","sync"}}}};
    Host host({greeting},registry);
    auto report=host.check(file);
    expect(report.at(0).at("missing").empty() && report.at(0).at("dynamic").empty() &&
           report.at(0).at("blocked").empty() && started==0,"native manifest mismatch");
    host.load(file);
    expect(started==1 && host.sources().size()==3,"adapter activation or watch list");
    auto initial=host.status();
    auto read=[&](std::string version,int n) {
        auto value=host.call("reader","read");
        expect(value==Json::array({"hello",Json::array({version,n})}),"live code or counter changed");
    };
    read("version1",1);
    source("version2");
    host.check(file);
    read("version1",2);
    expect(host.status()==initial,"check changed state");
    source("version3","raise RuntimeError('new apply failed')");
    rejects([&]{host.load(file,{"marker"});},"new apply failed");
    auto rejected=host.status();
    expect(rejected.at("last_reload").at("retained")==true && rejected.at("last_reload").at("kind")=="ApplyFailed","missing reload rejection");
    rejected.erase("last_reload");
    expect(rejected==initial,"rejected version changed status");
    read("version1",3);
    source("version4","pass","['absent']");
    rejects([&]{host.load(file,{"marker"});},"lost a required service");
    read("version1",4);
    std::ofstream(sibling)<<"def broken(:\n";
    rejects([&]{host.check(file);},"no plugin");
    read("version1",5);
    // An unchanged consumer restarts against the version it was described
    // with. Its uncommitted disk edits must stay outside this transaction.
    std::ofstream(dir/"reader.py")<<"def incomplete(:\n";
    source("version5");
    host.load(file,{"marker"});
    read("version5",1);
    auto changed=host.status();
    expect(!changed.contains("last_reload"),"stale reload rejection");
    expect(changed.at("rows").at("other")==initial.at("rows").at("other") &&
           changed.at("rows").at("reader")!=initial.at("rows").at("reader") &&
           changed.at("runtimes").size()==2,"wrong target set");
    source("version6");
    host.load(file,{"marker"});
    read("version6",1);
    expect(host.status().at("runtimes").size()==2,"stale process retained");
    host.enable_config_edits(true);
    std::ofstream(file)<<Json{{"rows",Json::array()}};
    rejects([&]{host.call("rutis/loader","remove",{"marker"});},"changed on disk");
    read("version6",2);
    expect(Json::parse(std::ifstream(file)).at("rows").empty(),"edited concurrent config");
    host.shutdown();
    expect(host.status().at("runtimes").empty(),"shutdown leaked session");
}
int main(int argc,char** argv) {
    if (argc!=3) return 2;
    try {RUTIS_CHECKED(run, argv[1],argv[2]);}
    catch (const std::exception& e) {std::cerr<<e.what()<<'\n'; return 1;}
}
