#pragma once
#include <rutis/core.hpp>
#include "compiler.hpp"
#include <mutex>

namespace rutis::resident {
// The plugin, its generation and its mutable state outlive the replaceable function.
struct Slot {
    struct Data {
        std::mutex mutex;
        std::atomic_int state{0};
        std::shared_ptr<Transform> active;
    };
    std::shared_ptr<Data> data=std::make_shared<Data>();

    void swap(std::shared_ptr<Transform>& next) {
        std::lock_guard lock(data->mutex);
        data->active.swap(next);
    }

    Plugin plugin() {
        Json shape = {{"eval","sync"},{"step","sync"},{"state","sync"}};
        return {"resident","1",{},[data=data,shape](Context ctx, const Json&) {
            ctx.provide("rutis/compute",{shape,[data](auto& method, auto& args) -> Json {
                if (method=="state") {
                    if (!args.empty()) throw std::invalid_argument("state takes no arguments");
                    return data->state.load();
                }
                if (args.size()!=1) throw std::invalid_argument("expected one integer");
                int x = args.at(0).template get<int>();
                // Pin the executable image through the entire call, including
                // a late return after rollback or host shutdown.
                std::shared_ptr<Transform> active;
                { std::lock_guard lock(data->mutex); active=data->active; }
                int result = active ? active->eval(x,data->state.load()) : x;
                if (method=="step") data->state=result;
                return result;
            }});
        },Json::object(),{},{},{{"rutis/compute",shape}}};
    }
};
} // namespace rutis::resident
