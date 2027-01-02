#pragma once
#include <rutis/host.hpp>
#include <cstdlib>
#include <iostream>
#include <stdexcept>

namespace rutis::detail {
inline std::string inspector(const char* variable,unsigned fallback) {
    auto value=std::getenv(variable);
    std::string name=value && *value ? value : std::to_string(fallback);
    auto start=name.rfind(':');
    auto host=start==name.npos ? "127.0.0.1" : name.substr(0,start);
    auto port=start==name.npos ? name : name.substr(start+1);
    if ((host!="127.0.0.1" && host!="localhost" && host!="[::1]") || port.empty() ||
        port.size()>5 || port.find_first_not_of("0123456789")!=port.npos ||
        std::stoul(port)>65535 || std::stoul(port)==0)
        throw std::runtime_error(std::string(variable)+": use a loopback host and port, for example 127.0.0.1:9230");
    return std::string(host)+":"+std::to_string(std::stoul(port));
}

inline RuntimePolicy debug_policy(bool stdio) {
    RuntimePolicy policy;
    policy.greeting=std::chrono::milliseconds(0);
    // During a hot upgrade both generations can be running. Never take
    // the old debugger down just to launch its replacement.
    policy.prepare_launch=[stdio,node=0u,bun=0u,go=0u](RuntimeCommand& cmd) mutable {
        std::string message;
        if (cmd.endpoint=="py") {
            if (stdio) throw std::runtime_error("Python pdb needs standard input. Run dev --debug without --stdio and use rutis-host call");
            cmd.terminal=true;
            message="Python breakpoint() opens pdb in this terminal";
        } else if (cmd.endpoint=="node") {
            auto addr=node++ ? "127.0.0.1:0" : inspector("RUTIS_NODE_INSPECT",9229);
            cmd.argv.insert(cmd.argv.begin()+1,"--inspect="+addr);
            message="Node inspector "+addr+" (chrome://inspect, see the WebSocket URL below)";
        } else if (cmd.endpoint=="bun") {
            auto addr=(bun++ ? "127.0.0.1:"+std::to_string(6499+bun%1000) : inspector("RUTIS_BUN_INSPECT",6499))+"/rutis";
            cmd.argv.insert(cmd.argv.begin()+1,"--inspect="+addr);
            message="Bun inspector ws://"+addr;
        } else if (cmd.endpoint.starts_with("go-")) {
            auto addr=go++ ? "127.0.0.1:0" : inspector("RUTIS_GO_INSPECT",2345);
            cmd.debugger={"dlv","exec","--headless","--listen="+addr,"--api-version=2","--accept-multiclient","--continue"};
            message="Go under Delve at "+addr+" (dlv connect, install dlv with go install github.com/go-delve/delve/cmd/dlv@latest)";
        } else throw std::runtime_error("no debugger for "+cmd.endpoint+". Run dev without --debug");
        cmd.debug=true;
        std::cerr<<"rutis-host dev: debugging: "<<message<<'\n';
    };
    return policy;
}
}
