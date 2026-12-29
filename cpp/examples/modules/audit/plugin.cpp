#include <rutis/module.hpp>

void plugin(rutis::Module& ctx) {
    if (ctx.defining()) {
        ctx.on("counter.changed");
        ctx.provide("audit","count");
        return;
    }
    if (ctx.starting() && !ctx.previous_version()) ctx.save(ctx.integer(0));
    if (ctx.event("counter.changed")) ctx.save(ctx.integer(ctx.number(ctx.state())+1));
    if (ctx.method("count")) ctx.reply(ctx.state());
}
