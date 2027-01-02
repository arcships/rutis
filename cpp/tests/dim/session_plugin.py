"""Test-only Dim tool. Resolve the installed host on every call, including after rollback."""
import asyncio
import json
from pathlib import Path
from rutis import define_plugin

inject = ["partRegistry"]
provides = {}


async def install(ctx, config):
    identity = await ctx.use("sessionScope").describe()

    async def execute(call, cancelled):
        assert identity["sessionId"] == call["sessionId"]
        root = Path(__file__).resolve().parent
        child = await asyncio.create_subprocess_exec(
            root / "active", "call", "--config", root / "rutis.json", "releaseProbe.read",
            json.dumps(call["arguments"]["text"]), stdout=asyncio.subprocess.PIPE,
            stderr=asyncio.subprocess.PIPE, cwd=root)
        stdout, stderr = await asyncio.wait_for(child.communicate(), 20)
        if child.returncode != 0:
            raise RuntimeError(stderr.decode())
        result = json.loads(stdout)
        result.update(session=identity["sessionId"], branch=call["branchId"])
        return {"content": json.dumps(result)}

    await ctx.use("toolRegistry").register({
        "name": "py_echo", "description": "Dim release transport", "inputSchema": {"type": "object"},
        "source": "extension", "risk": "session",
    }, execute)


part = define_plugin(install, inject=["sessionScope", "toolRegistry"], name="PythonSessionPart")


async def apply(ctx, config):
    await ctx.use("partRegistry").registerDefinition("session", "PythonSessionPart", part)
