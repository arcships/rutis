#include <rutis/host.hpp>
#include "../src/local.hpp"
#include <chrono>
#include <filesystem>
#include <iostream>
#include <thread>

using namespace std::chrono_literals;
using namespace rutis;
namespace {
void verify(bool ok,const std::string& error) {
    if (!ok) throw std::runtime_error(error);
}
void exchange(LocalConnection& peer) {
    peer.channel->send_line("who");
    std::string line;
    verify(peer.channel->read_line(line,10s),"no response from child");
    verify(line==std::to_string(peer.process->pid()),"wrong child replied");
}
void siblings(const std::string& python) {
    auto cwd=std::filesystem::current_path();
    std::atomic_bool cancel{false};
    for (int round=0;round<8;++round) {
        LocalConnection children[2];
        std::exception_ptr errors[2];
        auto launch=[&](int index) {
            try {
                RuntimeCommand cmd{{python,"peer.py"},cwd,cwd,"test"+std::to_string(index),""};
                children[index]=start_local(cmd,std::chrono::steady_clock::now()+30s,cancel,1048576);
            } catch (...) {errors[index]=std::current_exception();}
        };
        std::thread one(launch,0),two(launch,1);
        one.join();
        two.join();
        for (auto error : errors) if (error) std::rethrow_exception(error);
        for (auto& c : children) exchange(c);
        auto close=[](LocalConnection& c) {
            auto pid=c.process->pid();
            c.channel.reset();
            verify(c.process->finish(),"child missed EOF");
            verify(std::filesystem::exists(std::to_string(pid)+".closed"),"missing session end");
            c.process.reset();
        };
        close(children[round%2]);
        exchange(children[1-round%2]);
        close(children[1-round%2]);
        std::cout<<"closed"<<std::endl;
        std::string line;
        verify(bool(std::getline(std::cin,line)) && (line=="next" || line=="next\r"),"unacknowledged round");
    }
}
}
int main(int argc,char** argv) {
    try {
        if (argc==2) {siblings(argv[1]);return 0;}
        {
            Host host;
            host.load("rutis.json");
            std::cout<<"rutis> "<<Json{{"ok",true},{"value",host.status()}}.dump()<<std::endl;
            std::string action;
            if (std::getline(std::cin,action) && (action=="busy" || action=="busy\r")) host.call("probe","block");
            // Deliberately drop a live host without an explicit shutdown.
        }
        std::cout<<"dropped"<<std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr<<e.what()<<std::endl;
        return 1;
    }
}
