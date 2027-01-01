#include <rutis/core.hpp>
#include <iostream>

int main() {
    int cleaned=0;
    rutis::Core core;
    rutis::Plugin producer{"producer","1",{},[&](rutis::Context ctx,const rutis::Json&){
        ctx.effect([&]{ ++cleaned; });
        ctx.provide("answer",{{{"read","sync"}},[](auto&,auto&){ return 42; }});
    }};
    core.reconcile_transactional({producer});
    auto value=core.call("answer","read");
    core.shutdown();
    std::cout<<"answer="<<value.dump()<<" cleaned="<<cleaned<<'\n';
    return value==42 && cleaned==1 ? 0 : 1;
}
