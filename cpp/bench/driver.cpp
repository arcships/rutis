#include <rutis/host.hpp>
#include <algorithm>
#include <chrono>
#include <iostream>

using namespace rutis;
using Clock = std::chrono::steady_clock;
template<class F> double ms(F fn) {
    auto start = Clock::now();
    fn();
    return std::chrono::duration<double,std::milli>(Clock::now()-start).count();
}

void core_bench() {
    Json data;
    for (int n : {100,200,400,800}) {
        std::vector<Plugin> rows;
        for (int i=0; i<n; ++i) {
            auto name = std::to_string(i);
            rows.push_back({name,"1",i ? Names{std::to_string(i-1)} : Names{},[name](Context ctx,const Json&) {
                ctx.provide(name,{{{"get","sync"}},[](auto&,auto&){return 42;}});
            }});
        }
        for (bool reverse : {false,true}) {
            if (reverse) std::reverse(rows.begin(),rows.end());
            auto prefix=std::to_string(n)+(reverse ? "_reverse" : "_forward");
            for (int i=0; i<12; ++i) {
                Core core;
                auto elapsed = ms([&]{core.reconcile(rows);});
                if (core.providers().size()!=rows.size()) throw std::logic_error("chain did not start");
                if (i) data[prefix].push_back(elapsed);
                if (n!=800 || !reverse) continue;
                auto idle = ms([&]{for (int j=0;j<100;++j) core.settle();})/100;
                auto call = ms([&]{for (int j=0;j<1000;++j) core.call("799","get");})/1000;
                rows.front().revision=std::to_string(i+10);
                auto edit=ms([&]{core.reconcile(rows);});
                if (core.call("799","get")!=42) throw std::logic_error("wrong leaf");
                if (i) {
                    data["idle"].push_back(idle);
                    data["call"].push_back(call);
                    data["leaf_edit"].push_back(edit);
                }
            }
        }
    }
    std::cout<<data.dump()<<std::endl;
}

void host_bench(const std::string& file) {
    Host host;
    std::string cmd;
    while (std::getline(std::cin,cmd)) {
        if (!cmd.empty() && cmd.back()=='\r') cmd.pop_back();
        Json result;
        std::string error;
        auto elapsed=ms([&]{
            try {
                if (cmd=="check") host.check(file);
                else if (cmd=="config" || cmd=="cold") host.load(file);
                else if (cmd=="refresh" || cmd=="reject") host.load(file,{"marker"});
                else if (cmd=="calls") {
                    for (int i=0;i<100;++i) result=host.call("reader","read");
                } else if (cmd=="read") result=host.call("reader","read");
                else throw std::invalid_argument("bad command");
            } catch (const std::exception& e) {error=e.what();}
        });
        std::cout<<Json{{"ms",elapsed},{"value",result},{"error",error},{"status",host.status()}}.dump()<<std::endl;
    }
}
int main(int argc,char** argv) {
    if (argc==1) core_bench();
    else host_bench(argv[1]);
}
