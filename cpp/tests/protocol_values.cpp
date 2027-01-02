#include "../src/session.hpp"
#include <iostream>
#include <deque>
using namespace rutis;
namespace {
void expect(bool ok,const std::string& error) {if (!ok) throw std::runtime_error(error);}
template<class F> void refuse(F task,const std::string& reason) {
    try {task();} catch (const std::exception& e) {
        if (std::string(e.what()).find(reason)!=std::string::npos) return;
        throw std::runtime_error("expected "+reason+", got "+e.what());
    }
    throw std::runtime_error("expected refusal: "+reason);
}
struct Pipe : Transport {
    std::deque<std::string> input;
    std::vector<Json> output;
    void send_line(const std::string& line) override {output.push_back(Json::parse(line));}
    bool read_line(std::string& line,Millis) override {
        if (input.empty()) return false;
        line=std::move(input.front());
        input.pop_front();
        return true;
    }
    bool ready() const override {return !input.empty();}
};
Json peer(const char* name,bool full=true) {
    auto hello=Json::parse(Session::hello(name));
    if (!full) hello["capabilities"]=Json::array({"value-map"});
    return hello;
}
Json ref(int id,const std::string& kind="function") {
    return {{"type","reference"},{"value",{{"id",id},{"kind",kind},{"origin",Json::array({"peer:1"})},{"home",false}}}};
}
void scalars() {
    for (auto [tag,text] : std::vector<std::pair<std::string,std::string>>{
        {"bigint","01"},{"bigint","-0"},{"bigint",std::string(4301,'2')},{"decimal","1e3"},
        {"date","1900-02-29"},{"time","23:59:60"},{"instant","2001-01-01T10:00:00"},
        {"datetime","2001-01-01T10:00:00Z"},{"uuid","ABC"},{"bytes","TQ="},{"bytes","AB=="}})
        refuse([&]{Json::typed(tag,text);},"invalid tagged");
    Json::typed("date","2000-02-29");
    Json::typed("bigint",std::string(4300,'2'));
    auto set=[](Json items){return Json::typed("set",items);};
    refuse([&]{set(Json::array({1,1.0}));},"duplicate set element");
    refuse([&]{set(Json::array({-0.0,0}));},"duplicate set element");
    refuse([&]{set(Json::array({Json::typed("time","12:00:00.200"),Json::typed("time","12:00:00.2")}));},"duplicate");
    refuse([&]{set(Json::array({nullptr}));},"invalid set element");
    refuse([&]{set(Json::array({9007199254740992LL}));},"unsafe");
    refuse([&]{Json::typed("map",Json::array({Json::array({1,"a"}),Json::array({1.0,"b"})}));},"duplicate map key");
    refuse([&]{Json::typed("map",Json::array({Json::array({1})}));},"expected [key,value]");
    set(Json::array({true,1,"1",Json::typed("bigint","1"),Json::typed("decimal","1.0")}));
}
void backpressure() {
    Pipe io;
    References refs;
    Session* source=nullptr;
    bool ready=false;
    int accepted=0;
    Session live(io,"app","host",4,refs,[&](auto&,const std::string& method,auto&) -> Json {
        if (method=="large") source->defer_reply(33u*1024*1024,[]{return false;});
        if (method=="block") source->defer_reply(256,[&]{
            if (ready) ++accepted;
            return ready;
        });
        return nullptr;
    },{},peer("app"));
    source=&live;
    auto invoke=[&](int i,const char* method) {
        Json request={{"op","invoke"},{"id","app:"+std::to_string(i)},{"target","test"},{"path",Json::array()},
            {"method",method},{"args",refs.encode(live,Json::array())}};
        io.input.push_back(request.dump());
        live.receive();
        expect(live.fault.empty(),live.fault);
    };
    invoke(1,"block");
    invoke(2,"pass");
    expect(io.output.size()==1 && io.output[0].at("id")=="app:2","blocked another row");
    io.input.push_back(R"({"op":"cancel","id":"app:1"})");
    live.receive();
    expect(io.output.size()==2 && io.output.back().at("op")=="ack" && !live.pending(),"deferred cancel");
    invoke(3,"block");
    invoke(4,"large");
    expect(io.output.size()==3 && io.output.back().at("op")=="throw","deferred admission budget");
    ready=true;
    live.receive();
    live.receive();
    expect(accepted==1 && !live.pending() && io.output.size()==4 && io.output.back().at("id")=="app:3",
           "late delivery or missing reply");
}
void emit_order() {
    Pipe io;
    References refs;
    std::vector<int> started;
    Session live(io,"app","host",4,refs,[&](auto&,const std::string& method,const Json& args) -> Json {
        if (method=="probe") {started.push_back(0);return nullptr;}
        int n=args.at(0).at("n").get<int>();
        // A filter or listener acknowledgement pumps the same session. Later
        // emits must wait for this one's last listener, but ordinary RPCs run.
        if (n==1) while (io.ready()) live.receive();
        started.push_back(n);
        if (n==2) throw std::runtime_error("failed filter");
        return nullptr;
    },{},peer("app"));
    for (int n=1;n<=5;++n) {
        Json payload={{"mode","emit"},{"n",n}};
        Json request={{"op","invoke"},{"id","app:"+std::to_string(n)},{"target",""},{"path",Json::array()},
                      {"method",n==5?"probe":"events.dispatch"},{"awaited",false},
                      {"args",refs.encode(live,Json::array({payload}))}};
        io.input.push_back(request.dump());
    }
    io.input.push_back(R"({"op":"cancel","id":"app:3"})");
    live.receive();
    expect(live.fault.empty(),live.fault);
    expect(started==std::vector<int>{0,1,2,4},"reentrant emit order or cancellation");
    expect(!live.pending() && io.output.size()==5 && io.output[1].at("op")=="ack" &&
           io.output[3].at("op")=="throw" && io.output.back().at("value").at("type")=="undefined",
           "missing or incorrect emit response");
}
void cancel_parallel(bool settled) {
    Pipe caller,listener;
    References refs;
    Session* emitter=nullptr;
    Session target(listener,"listener","host",2,refs,{},[&](Millis){
        if (listener.ready()) target.receive();
        else emitter->receive();
    },peer("listener",settled));
    target.set_timeout(std::chrono::milliseconds(500));
    Session source(caller,"app","host",1,refs,[&](auto&,auto&,auto&) -> Json {
        auto ticket=target.begin_event({{"name","sample"},{"mode","parallel"}});
        if (!settled) listener.input.push_back(Json{{"op","return"},{"id",ticket},{"value",ref(9,"future")}}.dump());
        target.finish_parallel(ticket);
        return nullptr;
    },{},peer("app"));
    emitter=&source;
    caller.input.push_back(R"({"op":"invoke","id":"app:1","target":"","method":"dispatch","path":[],"args":{"type":"data","value":[]}})");
    caller.input.push_back(R"({"op":"cancel","id":"app:1"})");
    source.receive();
    expect(source.fault.empty() && target.fault.empty(),"cancel faulted peer");
    expect(caller.output.size()==1 && caller.output.front().at("op")=="ack","duplicate cancellation");
    auto& sent=listener.output;
    expect(sent.size()==(settled?2u:4u),"parallel cancellation frame count");
    expect(settled ? sent[0].at("settled")==true : !sent[0].contains("settled"),"settled negotiation");
    if (!settled) expect(sent[1].at("op")=="await" && sent[3].at("op")=="release","future fallback");
    auto& cancel=sent[settled?1:2];
    expect(cancel.at("op")=="cancel" && cancel.at("id")==sent[settled?0:1].at("id"),"wrong cancel target");
    listener.input.push_back(Json{{"op","ack"},{"id",cancel.at("id")}}.dump());
    target.receive();
    expect(target.fault.empty() && !target.pending() && !source.pending(),"cancel left outstanding calls");
}
void transfer() {
    Pipe a,b,c;
    References r;
    Session owner(a,"owner","host",1,r,{},{},peer("owner"));
    Session middle(b,"reader","host",2,r,{},{},peer("reader"));
    Session legacy(c,"legacy","host",3,r,{},{},peer("legacy",false));
    auto home=r.decode(owner,ref(17));
    auto target=Json::typed("map",Json::array({Json::array({1,home}),
                                             Json::array({"1",Json::typed("set",Json::array({2,3}))})}));
    auto frame=r.encode(middle,target);
    auto token=frame.at("value").at(0).at(1);
    auto id=token.at("value").at("id").get<uint64_t>();
    expect(token.at("value").at("origin").at(0)=="s1/peer:1","unqualified origin");
    token.at("value")["home"]=true;
    expect(r.encode(owner,r.decode(middle,token)).at("value").at("home")==true,"lost home");
    refuse([&]{r.decode(legacy,token);},"not granted");
    refuse([&]{r.encode(legacy,target);},"missing value-set");
    expect(c.output.empty(),"partial delivery");
    auto scalar=r.encode(middle,9007199254740993LL);
    expect(scalar.at("type")=="bigint" && scalar.at("value")=="9007199254740993","lost precision");
    Json large=Json::array({home,std::string(4096,'x')});
    refuse([&]{middle.invoke_async("service","method",large,false,{});},"over the limit");
    expect(middle.in_flight()==0 && b.output.empty(),"rejected frame reached transport");
    expect(r.decode(middle,token)==home,"old grant lost after failed frame");
    r.revoke(middle,frame);
    refuse([&]{r.release(middle,id,1);},"");
    r.sweep();
    expect(r.size()==0 && a.output.size()==1 && a.output.at(0).at("reference")==17,"forwarded grant leaked");
    auto duplicate=Json{{"type","data"},{"value","x"}};
    Json malformed={{"type","map"},{"value",Json::array({
        Json::array({duplicate,ref(18,"object")}),Json::array({duplicate,ref(19,"future")})})}};
    Json mixed={{"type","list"},{"value",Json::array({malformed,ref(20),Json{{"type","data"},{"value",ref(21)}}})}};
    refuse([&]{r.decode(owner,mixed);},"duplicate map key");
    expect(r.size()==0 && a.output.size()==4 && a.output.back().at("reference")==20,"rejected grants or opaque data");
    auto definition=r.decode(owner,ref(22,"plugin"));
    expect(r.encode(owner,definition).at("value").at("home")==true,"lost original plugin definition");
    refuse([&]{r.encode(middle,Json::array({definition}));},"only go back to its defining runtime");
    r.sweep();
    expect(!r.size() && a.output.size()==5 && a.output.back().at("reference")==22,"leaked plugin definition");
    Json deep=0;
    for (int i=0;i<64;++i) deep=Json::array({deep});
    r.encode(middle,deep);
    deep=Json::array({deep});
    refuse([&]{r.encode(middle,deep);},"nested too deep");
    refuse([&]{r.decode(middle,{{"type","data"},{"value",deep}});},"nested too deep");
    for (auto kind : {"function","object","future"}) {
        auto original=r.decode(owner,ref(22,kind));
        auto delivered=r.encode(middle,original);
        delivered.at("value")["home"]=true;
        expect(r.encode(owner,r.decode(middle,delivered)).at("value").at("id")==22,"wrong owner");
        r.sweep(&middle);
        expect(r.size()==0,"disconnect leaked");
    }
    // A malformed value refuses the invocation. The session stays routable.
    Pipe d;
    Session live(d,"client","host",4,r,[](auto&,auto&,auto& args){return args;},{},peer("client"));
    for (int i=0;i<2;++i) {
        Json input={{"op","invoke"},{"method","read"},{"target","test"},{"id","client:"+std::to_string(1+i)},
                    {"path",Json::array()},{"args",i?duplicate:malformed}};
        d.input.push_back(input.dump());
        live.receive();
        expect(live.fault.empty() && d.output.back().at("op")==Json(i?"return":"throw"),"refusal ended session");
    }
}
}
int main() {
    try {
        scalars();
        backpressure();
        emit_order();
        cancel_parallel(true);
        cancel_parallel(false);
        transfer();
        std::cout<<"PASS protocol tags, caps, precision, depth, no double revoke or leaked imports\n";
    } catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
