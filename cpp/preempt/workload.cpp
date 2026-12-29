#include <rutis/core.hpp>

namespace workload {
using namespace rutis;
std::atomic<unsigned> entered{0},workers{0},destroyed{0},cleaned{0};
std::atomic_bool escape{false};

void seen() {
    static thread_local bool counted=false;
    if (!counted) { ++workers; counted=true; }
}
Plugin spinner(int i) {
    return {"spin"+std::to_string(i),"1",{},[](Context ctx,const Json&) {
        seen();
        ctx.effect([]{ ++cleaned; });
        struct Guard { ~Guard(){ ++destroyed; } } guard;
        ++entered;
        // Escape is a fixture-only release for the ordinary compiler. The
        // scheduler build must retire the loop while it is still false.
        while (!escape.load(std::memory_order_relaxed)) {}
    }};
}
Plugin fast() {
    return {"fast","1",{},[](Context ctx,const Json&) {
        ctx.provide("fast",{{{"ping","sync"},{"compute","sync"}},[](auto& name,const Json& args)->Json {
            seen();
            if (name=="ping") return 42;
            auto x=args.at(0).get<uint64_t>();
            auto n=args.at(1).get<int>();
            for (int i=0;i<n;++i) {
                x^=x<<13;
                x^=x>>7;
                x^=x<<17;
            }
            return x;
        }});
    }};
}
}
