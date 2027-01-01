#include <rutis/host.hpp>
#include <iostream>
#include <stdexcept>

using namespace rutis;
namespace {
void require(bool ok,const std::string& what) {
    if (!ok) throw std::runtime_error(what);
}
uint64_t count(const Json& snapshot,const std::string& phase,const std::string& outcome="ok") {
    uint64_t result=0;
    for (const auto& row : snapshot.at("rows")) if (row.at("phase")==phase) {
        result+=row.at(outcome).get<uint64_t>();
        uint64_t samples=0,counts=0;
        require(row.at("buckets").size()==9,"bad histogram width");
        for (const auto& bucket : row.at("buckets")) samples+=bucket.get<uint64_t>();
        for (auto key : {"ok","error","cancelled","timeout","unknown"}) counts+=row.at(key).get<uint64_t>();
        require(samples==((phase=="Admission" || phase=="Selection")?0:counts),row.dump());
    }
    return result;
}
void exercise(const std::string& mode,bool map) {
    Plugin plugin{"private-user","v1",{},[](Context ctx,const Json&){
        ctx.effect([]{});
        ctx.provide("store",{{{"get","sync"}},[](auto&,auto&){return "private-result";}});
    }};
    Host root({plugin});
    Json cfg={{"observability",{{"mode",mode},{"source_map",map}}}};
    root.load_document(cfg);
    bool enabled=mode!="off";
    auto start=root.observability_snapshot();
    require(start.at("mode")==mode,"incorrect mode");
    auto apply=count(start,"Apply");
    require((apply>0)==enabled,"apply count");
    unsigned registered_at=__LINE__+1;
    auto listener=root.on("dynamic-secret",[&](auto&,auto&) -> Json {
        auto snap=root.observability_snapshot();
        require(snap.at("active_listeners")==int(enabled),"listener count during execution");
        return nullptr;
    });
    auto fail=root.on("trip",[](auto&,auto&) -> Json {throw std::runtime_error("sensitive failure");});
    root.dispatch("empty","emit");
    root.dispatch("dynamic-secret","emit",Json::array({"private payload"}));
    root.dispatch("dynamic-secret","serial");
    try {root.dispatch("trip","serial");throw std::logic_error("listener error ignored");}
    catch (const std::runtime_error& e) {require(std::string(e.what())=="sensitive failure",e.what());}
    root.off(listener);
    root.off(fail);
    root.dispatch("dynamic-secret","emit");
    auto snap=root.observability_snapshot();
    require(snap.at("active_listeners")==0,"listener survived off");
    require(count(snap,"Admission")==int(enabled) && count(snap,"Selection")==3*int(enabled),snap.dump());
    require(count(snap,"Listener")==2*int(enabled) && count(snap,"Listener","error")==int(enabled),snap.dump());
    require(root.call("store","get")=="private-result","test service");
    try {root.call("missing-secret","method");throw std::logic_error("lookup unexpectedly succeeded");}
    catch (const std::runtime_error&) {}
    for (int i=0;i<75;++i) root.call("store","get");
    snap=root.observability_snapshot();
    require(count(snap,"Lookup")==76*int(enabled) && count(snap,"Lookup","error")==int(enabled),snap.dump());
    require(snap.at("samples").size()==(mode=="sampled"?64u:0u),"sample limit");
    for (auto key : {"secret","sensitive","private","telemetry.cpp","dynamic"})
        require(snap.dump().find(key)==std::string::npos,"sensitive metric data");
    auto sites=root.observability_sites();
    require((sites.dump().find("telemetry.cpp")!=std::string::npos)==(map && enabled),sites.dump());
    if (map && enabled) {
        require(sites.at(6).at("line")==registered_at,sites.dump());
        for (unsigned i=0;i<300;++i) {
            auto id=root.on("tick",[](auto&,auto&){return nullptr;},false,false,{"controlled.cpp",i+1,5});
            root.dispatch("tick","emit");
            root.off(id);
        }
        require(root.observability_sites().size()==262,"unbounded source map");
        require(root.observability_snapshot().at("rows").size()<=263,"unbounded rows");
        require(root.inspect().dump().find("controlled.cpp")==std::string::npos,"registration path escaped");
    }
    auto next=cfg;
    next["observability"]["mode"]=enabled?"off":"metrics";
    try {root.load_document(next);throw std::logic_error("live mode changed");}
    catch (const std::runtime_error& e) {require(std::string(e.what()).find("requires restart")!=std::string::npos,e.what());}
    root.load_document(cfg);
    require(count(root.observability_snapshot(),"Apply")==apply,"unchanged plugin reapplied");
    root.shutdown();
    snap=root.observability_snapshot();
    require(count(snap,"Cleanup")==apply && !count(snap,"Cleanup","error"),snap.dump());
    if (!enabled) require(snap.at("rows").empty() && sites.empty(),"disabled instrumentation recorded work");
}
}
int main() {
    try {
        exercise("off",true);
        exercise("metrics",false);
        exercise("sampled",false);
        exercise("sampled",true);
        std::cout<<"PASS fixed phases, histograms, source map opt-in, 256 sites, 64 samples, restart and cleanup\n";
    } catch(const std::exception& e) {
        std::cerr<<e.what()<<'\n';
        return 1;
    }
}
