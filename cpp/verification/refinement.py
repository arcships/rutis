"""Compare independent TLC and native enumerations. No fingerprints as state identities."""
import json
from hashlib import sha256
from pathlib import Path
import re
import subprocess
import tempfile

if __package__:
    from .protocols import require
    from .observations import decisions, table_proof
else:
    from protocols import require
    from observations import decisions, table_proof

HERE = Path(__file__).resolve().parent
SRC = HERE.parent/"src"
# tuple width, initial states, reachable states, transitions for the release bounds
BOUNDS = {"CallCompletion": (7, 1, 16, 32), "NativeTransaction": (10, 1, 140, 312),
          "ModuleReload": (8, 1, 2360, 10379), "GraphMigration": (11, 27, 2889, 9612)}


def key(model, label):
    fields = {}
    for line in label.splitlines():
        name, value = line.removeprefix("/\\ ").split(" = ", 1)
        require(name not in fields, "duplicate state field "+name)
        fields[name] = value

    def boolean(name):
        return ("FALSE", "TRUE").index(fields.pop(name))

    def number(name):
        return int(fields.pop(name))

    def enum(name, values):
        return values.index(json.loads(fields.pop(name)))

    def mask(name, domain):
        value = fields.pop(name)
        require(value.startswith("{") and value.endswith("}"), "expected set")
        items = value[1:-1].split(", ") if value != "{}" else []
        require(len(items) == len(set(items)), "duplicate set member")
        return sum(1 << domain.index(item) for item in items)

    def vector(name):
        value = fields.pop(name)
        require(re.fullmatch(r"<<[0-3], [0-3], [0-3]>>", value), "expected vector")
        return list(map(int, value[2:-2].split(", ")))

    if model == "CallCompletion":
        xs = [boolean("pending"), boolean("tombstone"), boolean("open"),
              enum("callback", ["idle", "running", "done", "threw"]),
              number("settled"), boolean("replied"), boolean("released")]
    elif model == "NativeTransaction":
        xs = [enum("phase", ["live", "preparing", "checked", "failed", "published"])]
        xs += [mask(name, ["a", "b"]) for name in ("busy", "started", "cancelled", "durable", "staged", "applied")]
        xs += [number("version"), boolean("cleaned"), number("sibling")]
    elif model == "ModuleReload":
        xs = [number("top"), number("current"), number("pending")]
        xs += [mask(name, ["1", "2", "3", "4"]) for name in ("resident", "rejected")]
        calls = re.fullmatch(r"\(a :> ([0-4]) @@ b :> ([0-4]) @@ c :> ([0-4])\)", fields.pop("calls"))
        require(calls, "unexpected worker map")
        xs += list(map(int, calls.groups()))
    elif model == "GraphMigration":
        xs = [enum("phase", ["idle", "build", "aborted", "done"]), number("active"),
              boolean("bad"), number("reader"), mask("seen", ["1", "2", "3"])]
        xs += vector("links") + vector("pending")
    else:
        raise ValueError("unknown model")
    require(not fields and len(xs) == BOUNDS[model][0], "state schema changed")
    return bytes(xs).hex()


class Graph:
    def __init__(self):
        self.roots = set()
        self.edges = set()

    def validate(self, model):
        width, initial, states, transitions = BOUNDS[model]
        adjacent = {}
        for s, t in self.edges:
            adjacent.setdefault(s, set()).add(t)
        todo = list(self.roots)
        reached = set()
        while todo:
            s = todo.pop()
            if s not in reached:
                require(re.fullmatch("[0-9a-f]{"+str(2*width)+"}", s), "invalid tuple")
                reached.add(s)
                todo.extend(adjacent.get(s, ()))
        size = len(self.roots), len(reached), len(self.edges)
        require(reached == adjacent.keys() and size == (initial, states, transitions),
                f"{model} incomplete or unreachable graph {size}")
        return dict(initial=initial, states=states, transitions=transitions)

    def terms(self):
        # Sorting only canonicalizes order. Both data sets enter Lean separately.
        roots = json.dumps("\n".join(sorted(self.roots)))
        edges = json.dumps("\n".join(s+" "+t for s, t in sorted(self.edges)))
        return f"⟨{roots}, {edges}⟩"


def read_dot(model, path):
    nodes, edges, graph = {}, [], Graph()
    for line in path.read_text(encoding="utf8").splitlines():
        if " -> " in line:
            link = re.fullmatch(r'(-?\d+) -> (-?\d+) \[label="\w+",.*\];', line)
            require(link, f"unknown edge {line[:100]}")
            edges.append(link.groups())
        elif "label=" in line:
            node = re.fullmatch(r'(-?\d+) \[label=(".*")(,style = filled)?\];?', line)
            require(node and node[1] not in nodes, f"unknown or duplicate node {line[:100]}")
            state = key(model, json.loads(node[2]))
            nodes[node[1]] = state
            if node[3]:
                graph.roots.add(state)
        elif re.match(r"-?\d", line):
            raise ValueError("unknown TLC output "+line[:100])
    require(len(nodes) == len(set(nodes.values())), "non-injective state encoding")
    graph.edges = {(nodes[s], nodes[t]) for s, t in edges}
    graph.validate(model)
    require(len(nodes) == BOUNDS[model][2], "unreachable TLC states")
    return graph


def read_native(data):
    graphs = {name: Graph() for name in BOUNDS}
    for line in data.decode("ascii").splitlines():
        model, kind, *values = line.split()
        require(model in graphs, "unknown C++ observation")
        graph = graphs[model]
        if kind == "I" and len(values) == 1:
            graph.roots.add(values[0])
        elif kind == "E" and len(values) == 2:
            graph.edges.add(tuple(values))
        else:
            raise ValueError("invalid C++ graph record")
    for model, graph in graphs.items():
        graph.validate(model)
    return graphs


def capture(binary):
    raw = subprocess.check_output([binary], timeout=60).replace(b"\r\n", b"\n")
    read_native(raw)
    return raw


def certificate(tlc, native):
    parts = [(HERE/"Refinement.lean").read_text(encoding="utf8"), "namespace Rutis.Refinement"]
    for model in BOUNDS:
        parts.append(f"""
namespace {model}
def tla : System := {tlc[model].terms()}
def cpp : System := {native[model].terms()}
theorem same : Same tla cpp := by
  constructor
  · intro s; exact Iff.rfl
  · intro s t; exact Iff.rfl
theorem traces :
    (∀ s xs, Runs tla s xs ↔ Runs cpp s xs) ∧
    (∀ t, Behavior tla t ↔ Behavior cpp t) := same.allRuns
#print axioms traces
end {model}
""")
    parts.append("end Rutis.Refinement")
    return "\n".join(parts)


def kernel(lean, text, folder, name):
    path = folder/(name+".lean")
    path.write_text(text, encoding="utf8", newline="\n")
    result = subprocess.run([lean, "-DwarningAsError=true", str(path)], stdout=subprocess.PIPE,
                            stderr=subprocess.STDOUT, timeout=240)
    output = result.stdout.decode("utf8", "replace")
    errors = [s for s in output.splitlines() if "error:" in s]
    require(not result.returncode and "sorryAx" not in output and "native_decide" not in output,
            f"Lean rejected {name}\n"+"\n".join(errors[:2])+"\n"+output[:2400])
    return sha256(text.encode()).hexdigest()


def evidence(tlc, raw, proof):
    native = read_native(raw)
    counts = {}
    for name in BOUNDS:
        counts[name] = tlc[name].validate(name)
        require(tlc[name].roots == native[name].roots and tlc[name].edges == native[name].edges,
                name+" state graph differs")
    guards, ids = decisions()
    return dict(graphs=counts, decisions=ids, ticket_theorems=["atomicTicket","exclusiveAfterSignal",
                "allTickets","inlineAck"], certificate=sha256(proof.encode()).hexdigest(),
                projection=sha256(raw).hexdigest(), rules=sha256(guards.encode()).hexdigest())


def program(tlc, native, source=None):
    guards, _ = decisions(source)
    return (certificate(tlc, native)+"\nnamespace Rutis.Refinement\n"+guards+"\n"+table_proof()+
            "\n#print axioms completeDomain\nend Rutis.Refinement\n")


def compare(lean, binary, directory):
    tlc = {m: read_dot(m, directory/(m+".dot")) for m in BOUNDS}
    raw = capture(binary)
    native = read_native(raw)
    code = program(tlc, native)
    kernel(lean, code, directory, "Certificate")
    result = evidence(tlc, raw, code)
    (directory/"projection.txt").write_bytes(raw)
    for model, counts in result["graphs"].items():
        print("PASS Lean",model,counts["states"],"states",counts["transitions"],"transitions",flush=True)
    print("PASS Lean",len(result["decisions"]),"observations",flush=True)
    print("PASS Lean atomicTicket exclusiveAfterSignal allTickets inlineAck",flush=True)
    return result


def review(directory, expected):
    tlc = {m: read_dot(m, directory/(m+".dot")) for m in BOUNDS}
    raw = (directory/"projection.txt").read_bytes()
    code = program(tlc, read_native(raw))
    require((directory/"Certificate.lean").read_text(encoding="utf8") == code, "different Lean certificate")
    require(evidence(tlc, raw, code) == expected, "different refinement report")
    return expected


def negative_checks(lean, directory):
    # Rewire one target without changing transition counts. Also test edges
    # in both directions, and a real projected expression changed in memory.
    import copy
    tlc = {m: read_dot(m, directory/(m+".dot")) for m in BOUNDS}
    native = read_native((directory/"projection.txt").read_bytes())
    text = (SRC/"transition.hpp").read_text(encoding="utf8")
    mutations = []
    for label in ("missing", "extra", "target", "initial"):
        changed = copy.deepcopy(native)
        graph = changed["CallCompletion"]
        root = min(graph.roots)
        edge = min(graph.edges)
        if label == "initial":
            graph.roots = {min(t for s, t in graph.edges if s == root)}
        else:
            if label != "extra":
                graph.edges.remove(edge)
            if label != "missing":
                graph.edges.add((root, root))
        mutations.append((label, program(tlc, changed), "Iff.rfl"))
    mutations.append(("busy", program(tlc, native, text.replace("live && !running && !queued", "live && !running")),
                      "false"))
    source = (SRC/"session.cpp").read_text(encoding="utf8")
    stale = source.replace("outgoing_.erase(it);", "")
    mutations.append(("detach", program(tlc, native).replace(table_proof(),table_proof(stale)), "error:"))
    with tempfile.TemporaryDirectory() as tmp:
        for label, code, reason in mutations:
            try:
                kernel(lean, code, Path(tmp), "Negative")
            except ValueError as error:
                require(reason in str(error) and "error:" in str(error), "unexpected failure "+str(error))
                print("PASS Lean rejected",label,flush=True)
            else:
                raise ValueError("accepted changed "+label)
