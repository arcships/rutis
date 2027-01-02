#include <rutis/host.hpp>
#include <rutis/embedded.hpp>
#include "../src/live.hpp"
#include <thread>
#include <iostream>
#include <limits>
#include <stdexcept>

using namespace rutis;
using namespace std::chrono_literals;
static void check(bool ok,const char* why) {
    if (!ok) throw std::runtime_error(why);
}
template<class F> void rejects(F fn) {
    try {fn();} catch (const std::exception&) {return;}
    throw std::runtime_error("expected rejection");
}
static void ready(Host& host) {
    auto end=std::chrono::steady_clock::now()+5s;
    while (std::chrono::steady_clock::now()<end) {
        auto s=host.status();
        bool complete=true;
        for (auto name:{"js","py","fromjs","frompy"}) complete &= s.at("services").contains(name);
        if (complete) return;
        host.poll(5ms);
    }
    throw std::runtime_error(host.status().dump());
}
static void test(const std::filesystem::path& project) {
    std::vector<uint8_t> input(1024*1024);
    auto* original=input.data();
    Value root=std::move(input);
    check(root.buffer_data()==original,"vector move copied");
    std::vector<std::byte> block(64);
    auto* address=block.data();
    Value other=std::move(block);
    check(static_cast<void*>(other.buffer_data())==address,"std::byte move copied");
    std::vector<uint8_t> local{1,2,3};
    Value snapshot=local;
    local.clear();
    check(snapshot.buffer_data()[1]==2,"lvalue snapshot lost");
    auto view=root.slice(7,513);
    auto position=view.buffer_data();
    check(position==root.buffer_data()+7,"C++ slice copied");
    root=nullptr;
    rejects([&]{view.slice(512,2);});
    rejects([&]{view.slice(1,std::numeric_limits<size_t>::max());});
    rejects([&]{Value::array({view}).dump();});
    auto record=Value::object();
    record["__proto__"]=true;
    record[std::string("x\0y",3)]=std::string("a\0b",3);
    record["data"]=Value::array({nullptr,false,true,-42,2.25,"\xe4\xbd\xa0\xe5\xa5\xbd",
        std::numeric_limits<int64_t>::min(),std::numeric_limits<uint64_t>::max(),view});
    Value saved,fromPython;
    std::vector<Value> graphs;
    Value tree={{"list",Value::array({0,37})},{"text",std::string(2048,'x')}};
    auto shared=rutis::view(std::move(tree));
    rejects([&]{shared.dump();});
    rejects([&]{view_set(shared,"key",1);});
    {
        RuntimeRegistry registry;
        add_embedded_packages(registry);
        Host h({},std::move(registry));
        h.load(project);
        ready(h);
        // Build a chain through three real heaps. A rejected back edge
        // must neither mutate the target nor damage the earlier links.
        {
            auto first=h.call("py","graph");
            auto second=h.call("js","graph");
            auto third=h.call("frompy","graph");
            view_set(first,"next",second);
            view_set(second,"next",third);
            view_set(third,"back",41);
            bool blocked=false;
            try { view_set(third,"back",first); }
            catch (const std::exception& e) {
                if (std::string(e.what()).find("cross-heap cycle rejected")==std::string::npos) throw;
                blocked=true;
            }
            check(blocked && view_get(third,"back")==41,"cycle inserted or changed its target");
            auto tail=view_get(view_get(first,"next"),"next");
            view_set(tail,"back",42);
            check(view_get(third,"back")==42,"rejection broke earlier leases");
            view_set(first,"next",nullptr);
            view_set(second,"next",nullptr);
            std::cout<<"PASS three heaps, cycle rejected before mutation and surviving aliases\n";
        }
        auto py=h.call("py","aliases");
        check(py.at(1).buffer_data()==py.at(0).buffer_data()+2 && py.at(1).size()==3,"bytearray pin");
        check(py.at(2).size()==3 && py.at(2).buffer_data()[1]=='c',"strided byte copy");
        py.at(3).buffer_data()[0]='z';
        check(py.at(0).buffer_data()[0]=='a',"readonly alias");
        py=nullptr;
#ifdef RUTIS_TEST_V8
        auto js=h.call("js","aliases");
        check(js.at(1).buffer_data()==js.at(0).buffer_data()+2 &&
              js.at(2).buffer_data()+js.at(3).get<int>()==js.at(0).buffer_data(),"pooled buffer alias");
        check(h.call("fromjs","resizable").buffer_data()[9]==123,"resizable snapshot lost");
        rejects([&]{h.call("js","detached");});
#endif
        for (std::string sink:{"js","py"}) {
            auto src=sink=="js" ? "frompy" : "fromjs";
#if defined(RUTIS_TEST_V8)
            rejects([&]{h.call(src,"makeRing");});
#endif
            auto read=h.call(sink,"readGraph",Value::array({shared}));
            check(read==Value::array({37,2048,"x"}),"C++ shared tree");
            auto graph=h.call(sink,"graph");
            auto list=view_get(graph,"list");
            check(graph.is_live() && view_get(graph,"self")==graph,"native identity");
            rejects([&]{graph.dump();});
            view_set(list,0,graph);
            check(view_get(list,0)==graph,"graph edge");
            rejects([&]{view_set(graph,"foreign",shared);});
            graphs.push_back(graph);
            check(h.call(sink,"echo",Value::array({record}))==record,"typed record or view changed");
            auto zero=h.call(sink,"echo",Value::array({Value::buffer(0)}));
            check(zero.is_buffer() && !zero.size(),"empty buffer");
            auto many=h.call(sink,"__rutis_many",Value::array({"echo",Value::array({
                Value::array({view}),Value::array({view.slice(3,42)})})}));
            check(many.at(0)==view && many.at(1)==view.slice(3,42),"batch copied");
            position[2]=0;
            auto result=h.call(src,"relay",Value::array({view}));
            check(position[2]==17 && result.buffer_data()==position+3 && result.size()==509,
                  "cross-language slice copied");
            result.buffer_data()[0]=44;
            check(position[3]==44,"reverse mutation missing");
            auto copy=h.call(sink,"foreign");
            check(copy.size()==3 && copy.buffer_data()[1]=='b',"foreign byte import");
            for (auto method:{"cycle","invalid","overflow","malformed"})
                rejects([&]{h.call(sink,method);});
#ifndef RUTIS_TEST_V8
            if (sink=="py") continue;
#endif
            saved=h.call(src,"create");
            if (sink=="js") fromPython=saved;
            check(saved.buffer_data()[9]==123,"language-allocated buffer lost");
            h.load(project,{src});
            ready(h);
            auto retained=h.call(sink,"fetch");
            check(retained.buffer_data()+1==saved.buffer_data(),"async view lost after sender reload");
            h.load(project,{sink});
            ready(h);
            check(saved.buffer_data()[9]==123,"C++ view lost after receiver reload");
            std::cout<<"PASS "<<src<<" -> "<<sink<<" pointer identity, slices, batch, reload\n";
        }
        h.shutdown();
    }
    for (auto& g:graphs) {
        auto list=view_get(g,"list");
        check(view_size(list)==1 && view_get(list,0)==g,"graph lost after shutdown");
        auto title=view_get(g,"text");
        check(view_size(title)==512 && view_text(title).size()==1536,"text lost after shutdown");
        view_set(g,"count",12);
        check(view_get(g,"count")==12,"retired owner write");
    }
    graphs.clear();
    std::cout<<"PASS same-heap cycles, read-only C++ tree, text and teardown\n";
    check(saved.buffer_data()[9]==123,"view lost after shutdown");
    check(fromPython.buffer_data()[2]==44,"bytearray lost after shutdown");
}
int main(int argc,char** argv) {
    try {if (argc!=2) return 2; test(argv[1]);}
    catch (const std::exception& e) {std::cerr<<e.what()<<'\n';return 1;}
}
