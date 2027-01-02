#include <rutis/host.hpp>
#include <iostream>

// This plugin runs inside the C++ application. The same service can be
// consumed by native code or by a row from rutis.json.
rutis::Plugin greeter(std::string greeting) {
    return {"greeter",greeting,{},[greeting](rutis::Context ctx, const rutis::Json&) {
        ctx.provide("greeter",{
            {{"hello","sync"}},
            [greeting](const std::string&, const rutis::Json& args) {
                return greeting + ", " + args.at(0).get<std::string>() + "!";
            }
        });
    },rutis::Json::object(),{},{},{{"greeter",{{"hello","sync"}}}}};
}

int main(int argc, char** argv) {
    try {
        if (argc==2) {
            rutis::Host host({greeter("Hello")});
            auto plan = host.check(argv[1]);
            if (!plan.at(0).at("missing").empty() || !plan.at(0).at("dynamic").empty() ||
                !plan.at(0).at("blocked").empty()) throw std::runtime_error("cannot resolve greeter");
            host.load(argv[1]);
            auto result = host.call("welcome","everyone",rutis::Json::array({{"Ana","Bo"}}));
            std::cout << result << '\n';
            return result==rutis::Json::array({"Hello, Ana!","Hello, Bo!"}) ? 0 : 1;
        }
        rutis::Plugin listener{"listener","1",{"greeter"},[](rutis::Context ctx, const rutis::Json&) {
            std::cout << ctx.call("greeter","hello",{"Ana"}).get<std::string>() << '\n';
        }};
        rutis::Core core;
        core.reconcile({listener,greeter("Hello")});
        core.reconcile({listener,greeter("Hej")});
        return core.diagnostics().at("listener").state==rutis::State::running ? 0 : 1;
    } catch (const std::exception& e) {
        std::cerr << e.what() << '\n';
        return 1;
    }
}
