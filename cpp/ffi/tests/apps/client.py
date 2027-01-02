import os
import threading

from rutis.host import Host, RutisFFIError


def rows(n):
    return [{"id": "foreign", "name": "./plugin.mjs", "config": {"n": n}}]


def cycle():
    caller = threading.get_ident()
    seen = []

    def reply(method, payload):
        assert caller == threading.get_ident() and method == "echo"
        seen.append(payload)
        return b"host:" + payload

    with Host.start(config_path="rutis.json") as host:
        assert host.wait_ready(10000)["ready"]
        watch = host.watch(loader=True, timeout_ms=3000)
        host.register_service("feedback", reply, methods=["echo"])
        for n in (41, 42):
            host.reconcile(rows(n))
            assert next(watch)["kind"] == "loader_changed"
            assert host.call("foreign", "read") == f"host:{n}"
        try:
            host.reconcile(rows(13))
        except RutisFFIError as exc:
            assert "candidate refused" in str(exc), exc
        else:
            raise AssertionError("rejected update was accepted")
        failure = next(watch)
        assert failure["kind"] == "kernel_error" and "candidate refused" in failure["message"], failure
        assert host.call("foreign", "read") == "host:42"
        assert seen == [b"41", b"42", b"42"]
        host.reconcile([])
        assert next(watch)["kind"] == "loader_changed"
        host.unregister_service("feedback")
        assert host.shutdown(deadline_ms=5000)["clean"]
        assert list(watch) == []


for _ in range(2):
    cycle()
print(f"ok {os.getpid()}")
