import json
import rutis

held = None

def echo(x):
    return x

def remember(x):
    global held
    assert isinstance(x, memoryview)
    held = x
    x[0] = 17
    return x[1:-1]

def relay(x):
    def unexpected(*args, **kwargs):
        raise RuntimeError("JSON codec used during Python call")
    saved = json.loads, json.dumps
    json.loads = json.dumps = unexpected
    try:
        return rutis.call("js", "remember", x[2:])
    finally:
        json.loads, json.dumps = saved

def create():
    x = bytearray(1024)
    x[10] = 123
    view = rutis.call("js", "remember", x)
    assert x[0] == 17
    view[2] = 44
    assert x[3] == 44
    return view

def aliases():
    b = bytearray(b"abcdef")
    return [b, memoryview(b)[2:5], memoryview(b)[::2], memoryview(b).toreadonly()]

async def fetch():
    return held

def foreign():
    return b"abc"

def cycle():
    a = []
    a.append(a)
    return a

def makePeer(x):
    other = {"parent": x, "n": 42}
    x["peer"] = other
    return other

def makeRing():
    x = {}
    x["self"] = x
    assert rutis.call("js", "makePeer", x) is x["peer"]
    return rutis.view(x)

def graph():
    root = {"list": [1], "text": "猫" * 512}
    root["self"] = root
    return rutis.view(root)

def readGraph(root):
    return [root["list"][1], len(root["text"]), root["text"][0]]

def invalid():
    return memoryview(bytearray(8)).cast('I')

def overflow():
    return 2**64

def malformed():
    return {1: "value"}
