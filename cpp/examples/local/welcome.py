from rutis import define_plugin


def apply(ctx, config):
    greeter = ctx.use("greeter")

    class Welcome:
        async def everyone(self, names):
            return [greeter.hello(name) for name in names]

    ctx.provide("welcome", Welcome())


plugin = define_plugin(apply, inject=["greeter"], provides={"welcome": {"everyone": "async"}})
