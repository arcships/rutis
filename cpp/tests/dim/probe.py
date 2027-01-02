"""Run inside the selected host. Both services are provided by unmodified Dim plugins."""
from rutis import define_plugin


def apply(ctx, config):
    ocr = ctx.use("ocrHelper")
    drain = ctx.use("terminalDrain")

    class Probe:
        async def read(self, phase):
            row = await ocr.describe()
            await drain.wait()
            return dict(phase=phase, target=row["target"], contract=row["contract"], drained=True)

    ctx.provide("releaseProbe", Probe())


plugin = define_plugin(apply, inject=["ocrHelper", "terminalDrain"], provides={"releaseProbe":{"read":"async"}})
