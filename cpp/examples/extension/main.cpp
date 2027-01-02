#include <rutis/extension.hpp>
#include <iostream>
using namespace rutis;

namespace {
void ensure(bool ok) {
    if (!ok) throw std::runtime_error("extension test failed");
}

Extension tools(int& closed) {
    Extension ext;
    ext.name="tools";
    ext.plugins.push_back(Plugin{"math","1",{},[&](Context ctx,const Json&){
        ctx.effect([&closed]{++closed;});
        ctx.provide("math",{{{"base","sync"}},[](const auto&,const auto&){return 40;}});
    },Json::object(),{},{},{{"math",{{"base","sync"}}}}});
    ext.listeners.push_back({"plus",[](const Json& args,const Host::Next&){
        return args.at(0).get<int>()+2;
    }});
    ext.runtimes["sample"]=[](const std::string& entry,const Json&,const std::filesystem::path&){
        return RuntimePlan{entry,{},{},[entry]{
            Json methods={{"get","sync"}};
            return NativeModule{Json{{"inject",Json::array({"math"})},{"provides",{{entry,methods}}}},
                [entry,methods](Context ctx,const Json&){
                    ctx.provide(entry,{methods,[ctx](const auto&,const auto&){
                        return ctx.dispatch("plus","serial",Json::array({ctx.call("math","base")}));
                    }});
                },1,"sample"};
        }};
    };
    return ext;
}
}

int main(int argc,char** argv) {
    try {
        if (argc!=2) return 2;
        int closed=0;
        HostBuilder builder;
        auto reject=[&](Extension ext,const std::string& expected){
            try { builder.add(std::move(ext)); }
            catch (const std::invalid_argument& e) {ensure(expected==e.what());return;}
            throw std::runtime_error("bad extension accepted");
        };
        auto bad=tools(closed);
        bad.api=999;
        reject(bad,"unsupported extension API: tools");
        bad=tools(closed);
        bad.runtimes["aaa"]=bad.runtimes.at("sample");
        Extension reserved;
        reserved.name="reserved";
        reserved.runtimes["taken"]=bad.runtimes.at("sample");
        builder.add(std::move(reserved));
        bad.runtimes["taken"]=bad.runtimes.at("sample");
        reject(bad,"duplicate runtime: taken");
        auto ext=tools(closed);
        ext.runtimes["aaa"]=ext.runtimes.at("sample");
        builder.add(ext);
        reject(ext,"duplicate extension: tools");
        auto host=builder.build();
        host->check(argv[1]);
        host->load(argv[1]);
        auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(5);
        while (!host->status().at("services").contains("answer")) {
            if (std::chrono::steady_clock::now()>=deadline) throw std::runtime_error("answer did not start");
            host->poll(std::chrono::milliseconds(10));
        }
        ensure(host->call("answer","get")==42);
        ensure(host->inspect().at("extensions").at("tools").at("api")==1);
        host->shutdown();
        ensure(closed==1);
        std::cout<<"PASS extension lifecycle and runtime\n";
        return 0;
    } catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
