import asyncio
from pathlib import Path

from rutis import define_plugin


def apply(ctx, config):
    counter = ctx.use("counter")

    class Welcome:
        async def read(self):
            return counter.next()

        async def wait(self):
            # A deterministic gate for a concurrent caller in the example.
            while not Path(__file__).with_name("release").exists():
                await asyncio.sleep(.01)
            return 42

    ctx.provide("welcome", Welcome())


plugin = define_plugin(apply, inject=["counter"], provides={"welcome": {"read": "async", "wait": "async"}})
