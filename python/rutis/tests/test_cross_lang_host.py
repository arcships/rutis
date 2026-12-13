"""Live cross-language E2E test: Python Host loading a real Bun TypeScript plugin."""

from __future__ import annotations

import gc
import os
import pathlib
import shutil
import sys
import tempfile
import unittest

from rutis.host import Host


def _pid_alive(pid: int) -> bool:
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


class CrossLanguagePythonHostTest(unittest.TestCase):
    def _runtime_spec(self, tmp: str) -> tuple[str, dict[str, dict[str, str]]]:
        repo = pathlib.Path(__file__).resolve().parents[3]
        if sys.version_info >= (3, 12):
            os.environ["PYTHONPATH"] = str(repo / "python" / "rutis")
            return "py", {"py": {"project": tmp, "python": sys.executable}}
        bun_path = shutil.which("bun")
        if bun_path:
            return "bun", {"bun": {"project": tmp, "runtime": str(repo / "bun" / "rutis-bun"), "program": bun_path}}
        self.skipTest("neither Python >= 3.12 nor bun is available")
        raise AssertionError("unreachable")

    def test_drop_and_gc_without_shutdown_terminate_runtime_processes(self) -> None:
        if sys.platform == "win32":
            self.skipTest("POSIX os.kill(pid, 0) liveness probe requires Unix")
        with tempfile.TemporaryDirectory() as tmp:
            rt_name, runtimes = self._runtime_spec(tmp)
            # 1) Explicit drop() without shutdown().
            host = Host.start(config={"id": "py-drop-reap", "runtimes": runtimes})
            host.wait_ready(timeout_ms=20000)
            rt_info = next(r for r in host.status()["runtimes"] if r["name"] == rt_name)
            pid = int(rt_info["pid"])
            self.assertTrue(_pid_alive(pid), f"{rt_name} pid {pid} should be alive before drop()")
            host.drop()
            self.assertFalse(_pid_alive(pid), f"{rt_name} pid {pid} leaked after drop() without shutdown()")

            # 2) GC / __del__ without calling shutdown() or drop().
            host2 = Host.start(config={"id": "py-gc-reap", "runtimes": runtimes})
            host2.wait_ready(timeout_ms=20000)
            rt_info2 = next(r for r in host2.status()["runtimes"] if r["name"] == rt_name)
            pid2 = int(rt_info2["pid"])
            self.assertTrue(_pid_alive(pid2), f"{rt_name} pid {pid2} should be alive before GC")
            del host2
            gc.collect()
            self.assertFalse(_pid_alive(pid2), f"{rt_name} pid {pid2} leaked after GC without shutdown()")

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
