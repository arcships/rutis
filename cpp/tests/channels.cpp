#include <rutis/host.hpp>
#include <fstream>
#include <iostream>
#include <thread>

using namespace rutis;
using namespace std::chrono_literals;
namespace fs=std::filesystem;
namespace {
void require(bool ok,const std::string& why) { if (!ok) throw std::runtime_error(why); }
template<class F> void rejects(F run,const std::string& why) {
    try {run();} catch (const std::exception& e) {
        if (std::string(e.what()).find(why)!=std::string::npos) return;
        throw;
    }
    throw std::runtime_error("missing rejection: "+why);
}
using End=std::shared_ptr<Channel>;
void test(const fs::path& root) {
    fs::create_directories(root);
    std::ofstream(root/"a.json")<<R"({"id":"alpha","rows":[]})";
    std::ofstream(root/"b.json")<<R"({"id":"bravo","rows":[]})";
    Host a;
    Json shape={{"echo","sync"}};
    Plugin p{"example","1",{},[shape](Context ctx,const Json&){
        ctx.provide("denied",{shape,[](auto&,auto&) {return "secret";}});
        ctx.provide("answer",{shape,[](auto&,auto& args) {return args.at(0);}});
    },Json::object(),{},{},{{"answer",shape},{"denied",shape}}};
    Host b({p});
    a.set_import_policy(Publication::allow_list,{"answer"});
    a.channel_route("pipe");
    a.load(root/"a.json");
    b.load(root/"b.json");
    require(a.status().at("services").at("rutis/sessions")=="host","missing builtin");
    rejects([&]{a.open_channel("pipe",12);},"maxMessage");
    auto early=a.open_channel("pipe",512);
    for (int i=0;i<64;++i) require(early->receive("abc"),"premature backpressure");
    require(!early->receive("abc",1ms),"queue exceeded 64 messages");
    std::atomic_bool delivered{true};
    std::thread writer([&]{delivered=early->receive("abc",3s);});
    early->end("done");
    early->end("replaced");
    writer.join();
    require(!delivered && early->closed()=="done","close did not release writer");
    auto large=a.open_channel("pipe",512);
    rejects([&]{large->receive(std::string(513,'X'));},"maxMessage");
    require(large->closed()=="rejected" && large->reason()=="frame-too-large","maxMessage budget");
    auto invalid=a.open_channel("pipe");
    invalid->receive(R"({"op":"hello","endpoint":"alpha","version":5,"capabilities":[]})");
    a.poll(0ms);
    require(invalid->closed()=="rejected" && invalid->reason().find("endpoint mismatch")!=std::string::npos,"admission");
    End left=a.open_channel("pipe",512),right=b.open_channel("pipe",512);
    size_t chunks=0;
    auto copy=[&](End from,End to) {
        std::string message;
        while (from->take(message)) {
            require(message.size()<=512,"oversize outbound message");
            if (Json::parse(message).at("op")=="chunk") ++chunks;
            require(to->receive(message),"delivery failed");
            break;
        }
    };
    auto advance=[&](auto done) {
        auto until=std::chrono::steady_clock::now()+10s;
        for (;;) {
            copy(left,right);
            copy(right,left);
            a.poll(0ms);
            b.poll(0ms);
            if (done()) return;
            require(std::chrono::steady_clock::now()<until,"channel timeout");
            std::this_thread::yield();
        }
    };
    auto online=[&]{return a.status().at("services").contains("answer");};
    advance(online);
    auto binary=Json::typed("bytes",std::string(18000,'A'));
    auto echo=a.call_async("answer","echo",Json::array({binary}));
    advance([&]{return echo->done.load();});
    require(echo->get()==binary && chunks>100,"chunked binary mismatch");
    require(!a.status().at("services").contains("denied"),"import filter exposed denied service");
    rejects([&]{a.call("denied","echo");},"not available");
    auto resources=a.inspect().at("resources");
    require(resources.at("held_references")==1 && resources.at("references")==1,resources.dump());
    auto pending=a.call_async("answer","echo",Json::array({"held"}));
    a.poll(0ms);
    auto old=left;
    auto peer=right;
    left=a.open_channel("pipe",512);
    right=b.open_channel("pipe",512);
    advance([&]{return old->closed()=="replaced" && peer->closed()=="replaced" && pending->done && online();});
    require(!old->receive("late") && !peer->receive("late"),"old generation admitted data");
    require(!pending->error.empty(),"interrupted request succeeded");
    auto after=a.call_async("answer","echo",Json::array({91}));
    advance([&]{return after->done.load();});
    require(after->get()==91,"replacement failed");
    left->end("rejected","not admitted");
    right->end();
    for (int i=0;i<5;++i) {a.poll(0ms); b.poll(0ms);}
    require(!online() && left->reason()=="not admitted","stale service");
    for (auto host : {&a,&b}) {
        auto r=host->inspect().at("resources");
        for (auto name : {"channels","links","wire_calls","references","held_references","sessions","waits"})
            require(r.at(name)==0,r.dump());
    }
    auto hello=[](const char* name) {
        return Json{{"op","hello"},{"endpoint",name},{"version",5},{"capabilities",{"node"}}}.dump();
    };
    auto active=a.open_channel("pipe");
    require(active->receive(hello("device")),"hello");
    a.poll(0ms);
    require(active->closed().empty(),"first registration failed");
    auto handshaking=a.open_channel("pipe");
    require(handshaking->receive(hello("device")),"pending hello");
    a.revoke_peer("pipe","device");
    a.revoke_peer("pipe","device");
    auto denied=a.open_channel("pipe");
    auto sibling=a.open_channel("pipe");
    auto other=a.open_channel("another");
    require(denied->receive(hello("device")) && sibling->receive(hello("pad")) &&
            other->receive(hello("device")),"new hello");
    a.poll(0ms);
    for (auto client:{active,handshaking,denied})
        require(client->closed()=="rejected" && !client->receive("late"),"revoked peer installed");
    require(sibling->closed().empty() && other->closed().empty() &&
            a.inspect().at("resources").at("links")==2,"revocation removed a route or another peer");
    std::cout<<"PASS revoke preserves registration and refuses active, pending and later peer IDs\n";
    auto closing=a.open_channel("pipe",512);
    a.shutdown();
    require(closing->closed()=="done" && !closing->receive("late"),"channel escaped shutdown");
}
}
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    try {test(fs::path(argv[1]));}
    catch (const std::exception& e) {std::cerr<<e.what()<<'\n'; return 1;}
    std::cout<<"PASS memory channels, backpressure, chunked binary, takeover, rejection, terminal cleanup\n";
}
