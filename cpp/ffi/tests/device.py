"""Run unmodified Swift and JVM plugins over an application-owned connection."""
from contextlib import contextmanager
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
import sys
import tempfile
import threading
import time

ROOT = Path(__file__).resolve().parents[3]
os.environ["RUTIS_FFI_LIB"] = str(Path(sys.argv[1]).resolve())
os.environ["RUTIS_PYTHON_PATH"] = str(ROOT/"python/rutis")
sys.path[:0] = [str(ROOT/"cpp/tests"), str(ROOT/"python/rutis")]
from remote import PY, PROVIDER, project
from wire_values import WEATHER, normalized
from rutis.host import Host, RutisFFIError


@contextmanager
def connect(root, language, channel, endpoint, *, crash=False):
    command = json.loads(os.environ["RUTIS_"+language.upper()+"_EVENTS"])
    token = secrets.token_hex(32)
    with socket.socket() as listener:
        listener.bind(("127.0.0.1", 0))
        listener.settimeout(15)
        listener.listen()
        address = "tcp:127.0.0.1:" + str(listener.getsockname()[1])
        args = [*command, address, "--id", endpoint, "--peer", "main", str(root)]
        process = subprocess.Popen(args, cwd=root, env=dict(os.environ, RUTIS_CHANNEL_TOKEN=token))
        try:
            with listener.accept()[0] as peer, peer.makefile("rb") as stream:
                peer.settimeout(30)
                assert stream.readline(128) == (token+"\n").encode()
                failures, dispose = [], []
                acknowledged = threading.Event()
                def read():
                    try:
                        for line in stream:
                            assert line.endswith(b"\n")
                            if dispose:
                                reply = json.loads(line)
                                if reply["op"] == "return" and reply["id"] == dispose[0]:
                                    acknowledged.set()
                            channel.send(line[:-1])
                    except ConnectionResetError as e:
                        # The Windows JVM can reset on exit after replying to dispose.
                        if not (acknowledged.is_set() or crash):
                            failures.append(e)
                    except Exception as e:
                        failures.append(e)
                    finally:
                        channel.close()
                def write():
                    try:
                        while (data := channel.recv(30000)) is not None:
                            if json.loads(data).get("method") == "dispose":
                                dispose.append(json.loads(data)["id"])
                            peer.sendall(data+b"\n")
                    except Exception as e:
                        failures.append(e)
                    finally:
                        try:
                            peer.shutdown(socket.SHUT_WR)
                        except OSError:
                            pass
                threads = [threading.Thread(target=fn, daemon=True) for fn in (read,write)]
                for thread in threads:
                    thread.start()
                try:
                    yield process
                finally:
                    channel.close()
                    for thread in threads:
                        thread.join(5)
                assert not any(t.is_alive() for t in threads)
                assert not failures, failures
                assert acknowledged.is_set() != crash
            assert process.wait(5) == (17 if crash else 0)
        finally:
            if process.poll() is None:
                process.kill()
                process.wait()


def exercise(host, language):
    def call(method, *args):
        return host.call("weather",method,args)
    assert call("today") == "Oslo at 42"
    assert call("later") == "Oslo later"
    names = call("samples")
    checked = []
    for row in WEATHER["samples"]:
        key = row["sample"]
        if not key.startswith(language+"/"):
            continue
        assert key in names, key
        try:
            result = call("sample",key)
        except RutisFFIError as error:
            assert "throws" in row and error.code == 3004, (key,error)
        else:
            assert "returns" in row and normalized(result) == normalized(row["returns"]), (key,result,row)
        checked.append(key)
        assert call("echo",{"n":len(checked)}) == {"n":len(checked)}
    assert len(checked) >= 5, checked
    return len(checked)


def run(base, language, transport):
    root = project(base,language+"-"+transport)
    runtime = "device"
    weather = {"id":"forecast","name":runtime+":weather","config":{"city":"Oslo"}}
    initial = {"id":"main", "runtimes":PY, "rows":[PROVIDER,weather]}
    config = root/"rutis.json"
    config.write_text(json.dumps(initial),encoding="utf8")
    with Host.start(config_path=config,local_runtime=runtime,transport=transport) as host:
        with connect(root,language,host.local_channel,runtime):
            assert host.wait_ready(16000)["ready"]
            count = exercise(host,language)
            host.reconcile([PROVIDER,dict(weather,config={"city":"Lima"})])
            assert host.call("weather","today") == "Lima at 42"
            host.reconcile([PROVIDER])
            try:
                host.call("weather","today")
            except RutisFFIError as error:
                assert error.code == 3001, error
            else:
                raise AssertionError("withdrawn weather remained callable")
            assert host.call("clock","now") == 42
            report = host.shutdown(deadline_ms=5000)
            assert report["clean"], report
    print("PASS",language,transport,count,"weather samples, live update and clean close",flush=True)


def reconnect(base, language):
    root = project(base,language+"-reconnect")
    config = root/"rutis.json"
    config.write_text(json.dumps({"id":"main", "runtimes":PY, "rows":[PROVIDER]}),encoding="utf8")
    runtime = "application"
    weather = {"id":"forecast","name":runtime+":weather","config":{"city":"Bern"}}
    with Host.start(config_path=config) as host:
        def available(expect):
            deadline = time.monotonic()+10
            while True:
                state = host.status()
                if any(s["name"] == "weather" for s in state["services"]) == expect:
                    return state
                assert time.monotonic() < deadline, state
                time.sleep(.01)
        with host.open_channel() as first:
            host.reconcile([PROVIDER,weather])
            with connect(root,language,first,runtime,crash=True):
                state = available(True)
                assert host.call("weather","today") == "Bern at 42"
                try:
                    host.call("weather","crash")
                except RutisFFIError as e:
                    assert e.code == 3004, e
                else:
                    raise AssertionError("lost call returned success")
            assert not available(False)["calls"]
        assert host.call("clock","now") == 42
        with host.open_channel(transport="shm") as second:
            with connect(root,language,second,runtime):
                after = available(True)
                assert host.call("weather","today") == "Bern at 42"
                assert state["runtimes"] == after["runtimes"]
                report = host.shutdown(deadline_ms=5000)
                assert report["clean"], report
    print("PASS",language,"crash, openChannel reconnect, sibling unchanged",flush=True)


if __name__ == "__main__":
    if not __debug__:
        raise SystemExit("enable assertions")
    with tempfile.TemporaryDirectory(prefix="rutis bridge ") as tmp:
        for language in sys.argv[2:] or ("swift","kotlin"):
            for transport in ("memory","shm"):
                run(Path(tmp).resolve(),language,transport)
            reconnect(Path(tmp).resolve(),language)
