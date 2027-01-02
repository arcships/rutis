// Drive the production session, reference table and wait graph directly.
// A deterministic transport makes the order of cancel/return/release observable.
#include "checked.hpp"
#include "../src/session.hpp"
#include <rutis/host.hpp>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <vector>
using namespace rutis;
using namespace std::chrono_literals;

namespace {
void check(bool ok,const std::string& reason) {
    if (!ok) throw std::runtime_error(reason);
}
template<typename F> void rejects(F f,const std::string& why) {
    try { f(); } catch (const std::exception& e) {
        check(std::string(e.what()).find(why)!=std::string::npos,e.what());
        return;
    }
    throw std::runtime_error("expected rejection "+why);
}
struct Wire : Transport {
    std::deque<Json> frames;
    std::vector<Json> sent;
    Wire() {
        frames.push_back({{"op","hello"},{"version",5},{"endpoint","peer"},{"capabilities",{"runtime"}}});
    }
    void send_line(const std::string& s) override {sent.push_back(Json::parse(s));}
    bool ready() const override {return !frames.empty();}
    bool read_line(std::string& s,Millis) override {
        if (frames.empty()) return false;
        s=frames.front().dump();
        frames.pop_front();
        return true;
    }
    void push(Session& peer,Json frame) {
        frames.push_back(std::move(frame));
        peer.receive();
    }
    size_t count(const std::string& op) const {
        size_t n=0;
        for (auto& f:sent) if (f.at("op")==op) ++n;
        return n;
    }
};
Json value(int x) {return {{"type","data"},{"value",x}};}
Json ref(const char* kind,int n) {
    return {{"type","reference"},{"value",{{"kind",kind},{"id",n},{"home",false},{"origin",Json::array()}}}};
}
Json reply(const Json& id,const Json& v) {return {{"op","return"},{"id",id},{"value",v}};}
Json invoke(int n) {
    return {{"op","invoke"},{"target",""},{"id","peer:"+std::to_string(n)},{"method","test"},
            {"path",Json::array()},{"args",{{"type","data"},{"value",Json::array()}}}};
}

void cancellation() {
    for (int response=0;response<4;++response) {
        References refs;
        Wire wire;
        Session s(wire,"peer","host",1,refs,{},[](Millis){});
        bool stop=false;
        int callbacks=0;
        s.invoke_async("","slow",Json::array(),false,{[&]{return stop;},[&](Json,std::exception_ptr error){
            check(bool(error),"cancelled result lost its error");
            ++callbacks;
        }});
        auto id=wire.sent.back().at("id");
        stop=true;
        s.receive();
        check(callbacks==1 && s.in_flight()==0 && wire.count("cancel")==1 && s.pending()==1,"cancel did not detach");
        if (!response) wire.push(s,{{"op","ack"},{"id",id}});
        if (response==1) wire.push(s,reply(id,ref("future",55)));
        if (response==2) wire.push(s,reply(id,{{"type","list"},{"value",Json::array({ref("object",2),ref("function",3)})}}));
        if (response==3) wire.push(s,{{"op","throw"},{"id",id},{"error",{{"message","late"}}}});
        refs.sweep();
        check(s.fault.empty() && callbacks==1 && s.pending()==0 && refs.size()==0 &&
              wire.count("release")==size_t(response==3?0:response),"late grant or cancellation leak");
        int result=0;
        s.invoke_async("","next",Json::array(),false,{[]{return false;},[&](Json v,std::exception_ptr e){
            check(!e && v==42,"wrong reply");++result;
        }});
        auto next=wire.sent.back().at("id");
        check(id!=next,"call ID reused");
        wire.push(s,reply(next,value(42)));
        check(result==1 && s.fault.empty(),"cancel closed session");
        wire.push(s,reply(id,value(7)));
        check(s.fault.find("unknown request")!=std::string::npos && callbacks==1 && result==1,"duplicate reply accepted");
    }
}

void immediate_ack() {
    struct InlineWire : Wire {
        Session* session=nullptr;
        bool saw_pending=false;
        void send_line(const std::string& line) override {
            Wire::send_line(line);
            auto frame=sent.back();
            if (frame.at("op")!="cancel") return;
            // An observer at the transport boundary may immediately answer.
            // Avoid recursing on a request still visible to expire_calls.
            saw_pending=session->in_flight()!=0;
            if (!saw_pending) push(*session,{{"op","ack"},{"id",frame.at("id")}});
        }
    } wire;
    References refs;
    Session session(wire,"peer","host",1,refs,{},[](Millis){});
    wire.session=&session;
    int calls=0;
    session.invoke_async("","slow",Json::array(),false,{[]{return true;},[&](Json,std::exception_ptr error){
        if (error) ++calls;
    }});
    session.receive();
    check(!wire.saw_pending,"cancel exposed a request both live and cancelled");
    check(!session.pending() && !session.in_flight() && session.fault.empty() && calls==1,
          "inline acknowledgement failed to consume exactly one cancellation");
}

void settlement() {
    References refs;
    Wire wire;
    Session s(wire,"peer","host",1,refs,{},[](Millis){});
    int calls=0;
    s.invoke_async("","next",Json::array(),false,{[]{return false;},[&](Json,std::exception_ptr){
        ++calls;
        throw std::runtime_error("consumer failed");
    }});
    wire.push(s,reply(wire.sent.back().at("id"),value(1)));
    check(calls==1 && !s.in_flight() && s.fault.find("consumer failed")!=std::string::npos,
          "a throwing completion was settled twice");
}

void identities() {
    References refs;
    Wire wire;
    int calls=0;
    Session s(wire,"peer","host",1,refs,[&](auto&,auto&,auto&){return ++calls;},[](Millis){});
    wire.push(s,invoke(1));
    wire.push(s,invoke(1));
    check(calls==1 && s.fault.find("invalid invocation identity")!=std::string::npos,"duplicate invocation");
    rejects([&]{s.control("next");},"invalid invocation identity");
    check(wire.count("return")==1 && !s.pending(),"closed session replayed a call");
}

void backlog() {
    References refs;
    Wire wire;
    bool flush=false;
    Session s(wire,"peer","host",1,refs,[&](auto&,auto&,auto&){
        s.defer_reply(1024,[&]{return flush;});
        return Json(nullptr);
    },[](Millis){});
    for (int i=1;i<=65;++i) wire.push(s,invoke(i));
    check(s.pending()==64 && wire.count("throw")==1 &&
          wire.sent.back().at("error").at("message")=="channel receive backlog","backlog limit ignored");
    wire.push(s,{{"op","cancel"},{"id","peer:1"}});
    check(s.pending()==63 && wire.count("ack")==1,"reader blocked cancellation");
    wire.push(s,invoke(66));
    flush=true;
    s.receive();
    check(wire.count("return")==64 && !s.pending() && s.fault.empty(),"accepted replies did not drain");
}

void disconnect() {
    References refs;
    Wire wire;
    int finished=0;
    Session s(wire,"peer","host",1,refs,[&](auto&,auto&,auto&){
        s.defer_reply(1,[]{return false;});
        return Json(nullptr);
    },[](Millis){});
    wire.push(s,invoke(1));
    s.invoke_async("","slow",Json::array(),false,{[]{return true;},[&](Json,std::exception_ptr){++finished;}});
    s.receive();
    check(s.pending()==2 && finished==1,"expected cancellation tombstone and deferred reply");
    int reports=0;
    refs.report=[&](auto*,auto& row,auto& detail){
        check(row=="row" && detail.find("listener of notice failed")!=std::string::npos,"wrong emission failure");
        ++reports;
    };
    s.emit_event({{"name","notice"}},"row","plugin",std::chrono::steady_clock::now(),{});
    s.fault="connection ended";
    s.receive();
    s.receive();
    s.finish_events("row");
    check(reports==1,"pending emission not reported exactly once");
    check(!s.pending() && !s.in_flight() && finished==1,"closed session retained pending entries");
}

void grants() {
    References refs;
    Wire caller,callee;
    Session a(caller,"peer","host",1,refs,{},[](Millis){});
    Session b(callee,"peer","host",2,refs,{},[](Millis){});
    auto target=refs.decode(a,ref("function",9));
    auto id=refs.encode(b,target).at("value").at("id").get<uint64_t>();
    refs.encode(b,target);
    auto pinned=refs.hold_arguments(Json::array({target,Json{{"alias",target}}}));
    refs.release(b,id,1);
    rejects([&]{refs.release(b,id,2);},"invalid release count");
    refs.sweep();
    check(refs.size()==1 && !caller.count("release"),"partial release dropped target");
    refs.release(b,id,1);
    refs.sweep();
    check(refs.held()==1 && refs.size()==1 && !caller.count("release"),"unpinned argument");
    pinned.reset();
    refs.sweep();
    refs.sweep();
    check(refs.size()==0 && !refs.held() && caller.count("release")==1 &&
          caller.sent.back().at("reference")==9,"relay did not release its import exactly once");
    auto bad=Json{{"type","list"},{"value",Json::array({ref("object",3),value(4),ref("invalid",5),ref("object",6)})}};
    rejects([&]{refs.decode(a,bad);},"invalid reference");
    check(refs.size()==0 && caller.count("release")==4,"failed frame leaked argument references");
}

void stacked_waits() {
    for (bool reentrant : {true,false}) for (bool third : {true,false}) {
        WaitGraph graph;
        graph.add("a/","a/1",{"c/1"},true,reentrant,false);
        if (third) graph.add("b/","b/1",{"c/1","a/1","a/2"},false,false,false);
        else graph.add("x/","x/1",{"a/1","a/2"},false,false,false);
        graph.add("a/","a/3",{},true,reentrant,true);
        rejects([&]{graph.add("c/","c/2",{"a/3","a/4"},true,false,false);},"SyncWaitCycle");
        check(graph.size()==3,"failed wait polluted graph");
        graph.add("c/","c/3",{"c/1","a/1","a/5"},true,false,false);
        graph.remove("c/3");
        graph.remove("a/1");
        graph.add("c/","c/4",{"a/3","a/4"},true,false,false);
        for (auto id:{"c/4","a/3","b/1","x/1"}) graph.remove(id);
        check(!graph.size(),"stale waits after cancellation");
    }
}

void reentry() {
    for (bool sync : {false,true}) {
        References refs;
        Wire wire;
        Session s(wire,"peer","host",1,refs,[&](auto&,auto&,auto&){return s.control("nested");},[&](Millis){s.receive();});
        s.set_timeout(500ms);
        auto f=invoke(1);
        f["sync"]=sync;
        wire.frames.push_back(f);
        if (!sync) wire.frames.push_back(reply("host:1",value(19)));
        s.receive();
        auto& last=wire.sent.back();
        if (sync) check(last.at("error").at("name")=="SyncWaitCycle","nested wait not refused");
        else check(last.at("value").at("value")==19,"unrelated async work refused");
        check(refs.waits.size()==0 && s.pending()==0 && s.fault.empty(),"wait edge outlived request");
    }
}

void catalog(const std::filesystem::path& file) {
    Host host;
    int delivered=0,framework=0;
    host.on("changed",[&](auto&,auto&){++delivered;return nullptr;});
    host.on("rutis/service",[&](auto&,auto&){++framework;return nullptr;});
    auto load=[&](const std::string& policy) {
        Json rule={{"mode","serial"},{"on_mismatch",policy}};
        std::ofstream(file)<<Json{{"rows",Json::array()},{"events",{{"changed",rule}}}}.dump();
        host.load(file);
    };
    load("error");
    rejects([&]{host.dispatch("changed","bail");},"event mode mismatch");
    rejects([&]{load("invalid");},"invalid event policy");
    rejects([&]{host.dispatch("changed","bail");},"event mode mismatch");
    check(delivered==0,"partial delivery or invalid catalog erased active rule");
    auto prior=framework;
    host.register_service("marker",{{{"get","sync"}},[](auto&,auto&){return 7;}});
    check(framework>prior,"catalog blocked framework event");
    host.unregister_service("marker");
    load("warn");
    host.dispatch("changed","bail");
    host.dispatch("changed","bail");
    check(delivered==2,"warning suppressed listener");
    load("error");
    rejects([&]{host.dispatch("changed","bail");},"event mode mismatch");
    check(delivered==2,"stale catalog after swap");
    host.shutdown();
}

void cancel_bound() {
    References refs;
    Wire wire;
    int results=0;
    Session peer(wire,"peer","host",1,refs,{},[](Millis){});
    for (int i=0;i<=4096;++i) {
        peer.invoke_async("","abandon",Json::array(),false,{[]{return true;},[&](Json,std::exception_ptr e) {
            if (e) ++results;
        }});
        peer.receive();
        if (i<4096) check(peer.fault.empty(),"premature cancellation limit");
    }
    check(peer.fault.find("too many unacknowledged cancellations")!=std::string::npos &&
          !peer.pending() && results==4097,"unbounded cancellation tombstones");
}

void cross_link() {
    References refs;
    Wire a,b;
    Session* far=nullptr;
    Session home(a,"peer","host",1,refs,[&](auto&,auto&,auto&){return far->control("across");},[](Millis){});
    bool routed=false;
    Session other(b,"peer","host",2,refs,[&](auto&,auto&,auto&){return home.control("back");},[&](Millis){
        check(!routed,"lost forwarding chain");
        routed=true;
        auto request=b.sent.back();
        auto nested=invoke(1);
        nested["sync"]=true;
        auto path=request.at("path");
        check(path.size()==1 && path.at(0)=="s1/peer:1","foreign call ID lost session identity");
        path.push_back(request.at("id"));
        nested["path"]=path;
        b.push(*far,nested);
        auto response=b.sent.back();
        check(response.at("op")=="throw" && response.at("error").at("name")=="SyncWaitCycle",
              "cross-link wait admitted");
        response["id"]=request.at("id");
        b.push(*far,response);
    });
    far=&other;
    home.set_timeout(1000ms);
    other.set_timeout(1000ms);
    auto entry=invoke(1);
    entry["sync"]=true;
    a.push(home,entry);
    check(routed && a.sent.back().at("error").at("name")=="SyncWaitCycle" &&
          home.fault.empty() && other.fault.empty() && !refs.waits.size(),"cross-link refused incorrectly");
}

void prefix_delivery(const std::filesystem::path& file) {
    std::string order;
    Plugin listener{"listener","1",{},[&](Context ctx,const Json&) {
        ListenerOptions prefix;
        prefix.prefix=true;
        ctx.listen("tree.",[&](auto&,auto&){order+="p";return nullptr;},prefix);
        ctx.on("tree.leaf",[&](auto&){order+="e";return nullptr;});
    }};
    Host host({listener});
    std::ofstream(file)<<R"({"rows":[]})";
    host.load(file);
    host.dispatch("tree.leaf","serial");
    host.dispatch("tree.branch","serial");
    host.dispatch("other","serial");
    check(order=="pep","prefix was omitted, reordered or overmatched");
    host.shutdown();
}

void snapshots() {
    Host host;
    std::string log;
    bool once=false;
    host.on("phase",[&](auto&,auto&){
        log+="a";
        if (!once) {
            once=true;
            host.on("phase",[&](auto&,auto&){log+="c";return nullptr;});
        }
        return nullptr;
    });
    host.on("phase",[&](auto&,auto&){log+="b";return nullptr;});
    host.dispatch("phase","serial");
    check(log=="ab","fresh listener entered an older snapshot");
    host.dispatch("phase","serial");
    check(log=="ababc","listener missing, out of order or duplicated");
}
}
int main(int argc,char** argv) {
    if (argc!=2) return 2;
    try {
        RUTIS_CHECKED(cancellation);
        RUTIS_CHECKED(identities);
        RUTIS_CHECKED(backlog);
        RUTIS_CHECKED(grants);
        RUTIS_CHECKED(stacked_waits);
        RUTIS_CHECKED(reentry);
        RUTIS_CHECKED(catalog,argv[1]);
        RUTIS_CHECKED(snapshots);
        RUTIS_CHECKED(disconnect);
        RUTIS_CHECKED(settlement);
        RUTIS_CHECKED(immediate_ack);
        RUTIS_CHECKED(cancel_bound);
        RUTIS_CHECKED(cross_link);
        RUTIS_CHECKED(prefix_delivery,argv[1]);
    } catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
