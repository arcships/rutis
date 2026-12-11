"""Live cross-language E2E test: Python Host loading a real Bun TypeScript plugin."""

from __future__ import annotations

import pathlib
import shutil
import tempfile
import unittest

from rutis.host import Host


class CrossLanguagePythonHostTest(unittest.TestCase):
    def test_python_host_loads_bun_plugin_and_injects_python_service(self) -> None:
        bun_path = shutil.which("bun")
        if not bun_path:
            self.skipTest("bun not installed")

        repo = pathlib.Path(__file__).resolve().parents[3]
        bun_runtime = repo / "bun" / "rutis-bun"
        bun_greeter = bun_runtime / "test" / "fixtures" / "sdk" / "greeter.ts"

        with tempfile.TemporaryDirectory() as tmp:
            with Host.start(
                config={
                    "id": "py-cross-lang-host",
                    "runtimes": {
                        "bun": {
                            "project": tmp,
                            "runtime": str(bun_runtime),
                            "program": bun_path,
                        },
                    },
                    "rows": [
                        {"id": "bun-greeter", "name": f"bun:{bun_greeter}"},
                    ],
                },
            ) as host:
                host.register_service(
                    "clock",
                    lambda method, _payload: b"2026-12-11T19:00Z" if method == "now" else b"",
                    methods=["now"],
                )
                host.wait_ready(timeout_ms=20000)

                out = host.call("greeter", "hello", ["PyHost"])
                self.assertEqual(out, "Hello, PyHost at 2026-12-11T19:00Z")
                host.shutdown(deadline_ms=5000, kill_processes=True)


if __name__ == "__main__":
    unittest.main()
