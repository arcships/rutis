"""Foreign service used only by installed-client tests."""
import os
from pathlib import Path

from rutis import define_plugin


def apply(ctx, config):
    number = config["n"]
    if number == 13:
        raise RuntimeError("candidate refused")
    owner = ctx.use("feedback")
    log = Path(__file__).with_name("lifecycle")

    def record(phase):
        with log.open("a") as output:
            print(os.getppid(), os.getpid(), phase, number, file=output)

    class Foreign:
        def read(self):
            return owner.echo(number)

    record("load")
    ctx.effect(lambda: record("close"))
    ctx.provide("foreign", Foreign())


plugin = define_plugin(apply, inject=["feedback"], provides={"foreign": {"read": "sync"}})
