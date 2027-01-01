#include "checked.hpp"
#include <rutis/core.hpp>
#include <rutis/config.hpp>
#include <fstream>
#include <iostream>
#include <optional>

using namespace rutis;

void require(bool ok, const std::string& why) {
    if (!ok) throw std::runtime_error(why);
}
void configs(const char* path) {
    auto cases = Json::parse(std::ifstream(path)).at("cases");
    int errors = 0;
    for (auto& c : cases) {
        auto check = check_config(c.at("schema"), c.value("config",Json(nullptr)));
        Json result;
        if (!check.errors.empty()) result["errors"] = check.errors;
        else result["config"] = check.config;
        if (result != c.at("then") || Json(check.warnings) != c.at("warnings")) {
            std::cerr << c.at("name") << " got " << result << " warnings " << Json(check.warnings) << '\n';
            ++errors;
        }
    }
    require(!errors,std::to_string(errors)+" configuration cases failed");
    std::cout << cases.size() << " configuration cases passed\n";
}

void lifecycle() {
    std::vector<std::string> log;
    std::optional<Context> saved;
    int starts = 0;
    Core core;
    Plugin leaf{"leaf","1",{"mid"},[&](Context ctx,const Json&) {
        require(ctx.call("mid","read") == 7,"nested binding");
        saved = ctx;
        ctx.effect([&]{ log.push_back("-leaf"); });
    }};
    Plugin middle{"middle","1",{"base"},[&](Context ctx,const Json&) {
        ctx.effect([&]{ log.push_back("-middle"); });
        ctx.provide("mid",{{{"read","sync"}},[ctx](auto&,auto&) { return ctx.call("base","get"); }});
    }};
    Plugin base{"base","1",{},[&](Context ctx,const Json&) {
        ctx.effect([&]{ log.push_back("-first"); });
        ctx.provide("base",{{{"get","sync"}},[](auto&,auto&){ return 7; }});
        ctx.effect([&]{ log.push_back("-last"); });
    }};
    Plugin unrelated{"independent","1",{},[&](Context,const Json&){ ++starts; }};
    core.reconcile({leaf,middle,unrelated});
    require(core.diagnostics().at("middle").missing==Names{"base"} && !saved,"gating");
    core.reconcile({leaf,middle,unrelated,base});
    require(saved && starts==1,"activation");
    auto stale = *saved;
    base.revision = "2";
    core.reconcile({leaf,middle,unrelated,base});
    require(log==std::vector<std::string>{"-leaf","-middle","-last","-first"} && starts==1,"restart order");
    bool expired=false;
    try { stale.call("mid","read"); } catch (const std::exception&) { expired=true; }
    require(expired,"stale context");
    bool refused=false;
    try { core.reconcile({leaf,leaf}); } catch (const std::exception&) { refused=true; }
    require(refused && core.call("mid","read")==7,"atomic validation");
    int cleaned=0;
    Plugin broken{"broken","1",{},[&](Context ctx,const Json&) {
        ctx.effect([&]{ ++cleaned; });
        ctx.provide("temp",{{{"call","sync"}},[](auto&,auto&){return 1;}});
        ctx.effect([]{ throw std::runtime_error("cleanup"); });
        throw std::runtime_error("apply");
    }};
    core.reconcile({broken});
    require(cleaned==1 && core.providers().empty() && core.diagnostics().at("broken").error=="apply","rollback");
    require(core.take_errors().size()==1,"cleanup failure");
    core.shutdown();
    core.shutdown();
    require(cleaned==1,"cleanup once");
}
int main(int argc, char** argv) {
    try {
        RUTIS_CHECKED(lifecycle);
        if (argc==2) configs(argv[1]);
        return 0;
    } catch (const std::exception& e) { std::cerr << e.what() << '\n'; return 1; }
}
