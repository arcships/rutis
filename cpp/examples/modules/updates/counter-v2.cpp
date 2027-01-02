// Copy over counter/plugin.cpp. Version 1 saved an integer.
// Version 2 stores the value and a label together.
#include <rutis/module.hpp>
#include "step.hpp"

void plugin(rutis::Module& ctx) {
    if (ctx.defining()) {
        ctx.version(2);
        ctx.schema(R"({"type":"object","properties":{"increment":{"type":"integer","default":1}}})");
        ctx.provide("counter","next");
        ctx.provide("counter","value");
        ctx.provide("counter","details");
        return;
    }
    if (ctx.starting()) {
        if (ctx.previous_version()==2) return;
        if (ctx.previous_version()>2) {
            ctx.fail("unsupported counter state");
            return;
        }
        auto record=ctx.object();
        ctx.put(record,"count",ctx.previous_version()==1 ? ctx.state() : ctx.integer(0));
        ctx.put(record,"label",ctx.string("requests"));
        ctx.save(record);
        return;
    }
    if (ctx.method("next")) {
        auto record=ctx.state();
        auto n=ctx.number(ctx.get(record,"count"))+step(ctx.number(ctx.get(ctx.config(),"increment")));
        ctx.put(record,"count",ctx.integer(n));
        ctx.save(record);
        ctx.emit("counter.changed",ctx.list());
        ctx.reply(ctx.integer(n));
    }
    if (ctx.method("value")) ctx.reply(ctx.get(ctx.state(),"count"));
    if (ctx.method("details")) ctx.reply(ctx.state());
}
