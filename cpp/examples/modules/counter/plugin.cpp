#include <rutis/module.hpp>
#include "step.hpp"

void plugin(rutis::Module& ctx) {
    if (ctx.defining()) {
        ctx.version(1);
        ctx.schema(R"({"type":"object","properties":{"increment":{"type":"integer","default":1}}})");
        ctx.provide("counter","next");
        ctx.provide("counter","value");
        return;
    }
    if (ctx.starting()) {
        if (ctx.previous_version()>1) ctx.fail("counter downgrade needs migration");
        if (!ctx.previous_version()) ctx.save(ctx.integer(0));
        return;
    }
    if (ctx.method("next")) {
        auto n=ctx.number(ctx.state()) + step(ctx.number(ctx.get(ctx.config(),"increment")));
        ctx.save(ctx.integer(n));
        ctx.emit("counter.changed",ctx.list());
        ctx.reply(ctx.integer(n));
    }
    if (ctx.method("value")) ctx.reply(ctx.state());
}
