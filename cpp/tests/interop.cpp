#include <rutis/host.hpp>
#include <chrono>
#include <iostream>
#include <stdexcept>

using namespace rutis;
using namespace std::chrono_literals;
namespace {
void require(bool ok,const std::string& detail) {
    if (!ok) throw std::runtime_error(detail);
}
void timing(const std::filesystem::path& path) {
    Host host;
    host.load(path);
    require(host.call("worker","slow")=="slow","default call was cut short");
    host.set_call_timeout(0ms);
    require(host.call("relay","run",Json::array({"slow"}))=="slow","zero deadline was cut short");
    host.set_call_timeout(70ms);
    auto start=std::chrono::steady_clock::now();
    try {
        host.call("worker","slow");
        throw std::runtime_error("explicit call limit ignored");
    } catch (const std::exception& e) {
        std::string what=e.what();
        require(what.find("timed out")!=what.npos,what);
    }
    require(std::chrono::steady_clock::now()-start<1s,"cancellation waited for the late result");
    host.set_call_timeout(0ms);
    require(host.call("worker","plain")=="plain","next call used a stale reply");
    auto until=std::chrono::steady_clock::now()+1400ms;
    while (std::chrono::steady_clock::now()<until) host.poll(5ms);
    auto status=host.inspect().at("resources");
    for (auto name : {"waits","wire_calls","wire_pending","references"})
        require(status.at(name)==0,status.dump());
    require(host.shutdown_report().at("clean")==true,"dirty stop after late result");
}
void declarations(const std::filesystem::path& path) {
    for (auto policy : {Publication::refuse, Publication::allow_list}) {
        RuntimePolicy rules;
        rules.undeclared=policy;
        rules.allow={"worker"};
        Host h;
        h.set_runtime_policy(rules);
        h.load(path);
        auto initial=h.status();
        if (policy==Publication::refuse) {
            require(!initial.at("services").contains("worker"),initial.dump());
            auto& row=initial.at("rows").at("owner");
            require(row.at("state")=="failed" && row.at("error").text().find("worker")!=std::string::npos,initial.dump());
        } else {
            require(h.call("worker","plain")=="plain","allow list did not activate Cordis");
            require(h.call("caller","run",Json::array({"plain"}))=="plain","declared service blocked");
        }
    }
}
}
int main(int argc,char** argv) {
    try {
        if (argc!=2) return 2;
        timing(argv[1]);
        declarations(argv[1]);
        std::cout<<"PASS Cordis declarations, deadlines, late results and empty wait graph\n";
    } catch(const std::exception& e) {
        std::cerr<<e.what()<<'\n';
        return 1;
    }
}
