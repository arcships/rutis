#include <rutis/runtime.hpp>
#include "../src/network.hpp"
#include <iostream>

int main(int argc, char** argv) {
    rutis::RuntimeRegistry registry;
    for (int i=1; i<argc; ++i) {
        std::string feature=argv[i];
        auto sep=feature.find('=');
        auto name=feature.substr(0,sep);
        bool expected=feature.substr(sep+1)=="1";
        bool present=true;
        try {
            if (name=="network") rutis::net::validate("ws://127.0.0.1:1234",false);
            else (void)registry.at(name);
        } catch (const std::exception& e) {
            auto error=std::string(e.what());
            if (!error.starts_with("unknown runtime: ") && !error.starts_with("node transport disabled")) {
                std::cerr<<error<<'\n';
                return 2;
            }
            present=false;
        }
        if (present!=expected) {
            std::cerr<<"wrong runtime feature: "<<feature<<'\n';
            return 1;
        }
    }
}
