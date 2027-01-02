from rutis import define_plugin


def apply(ctx, config):
    class Greeter:
        def hello(self, name):
            return f"{config['greeting']}, {name}!"

    ctx.provide("greeter", Greeter())


plugin = define_plugin(
    apply,
    config={"type": "object", "properties": {"greeting": {"type": "string", "default": "Hello"}}},
    provides={"greeter": {"hello": "sync"}},
)
