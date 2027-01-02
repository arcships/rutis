"""Small closed front end for safety predicates, not a general C++ or TLA+ parser.

The maps below are explicit abstraction assumptions. Each binds a particular
source expression (in the named operator) to its observation at an owner-thread
decision point. Changing either side requires review. Lean checks all inputs.
"""
from pathlib import Path
import re

if __package__:
    from .protocols import require, ROOT
else:
    from protocols import require, ROOT

HERE = Path(__file__).resolve().parent
SRC = HERE.parent/"src"

# Production observations, including guard polarity. Check against actual
# sources as well as checking the bodies of the constexpr functions.
SITES = {
    "session.cpp": [
        "if (transition::deliver(fault.empty(),outgoing_.contains(id))) {",
        "if (transition::late(fault.empty(),cancelled_.contains(id))) {",
        "for (auto& id : chain) if (sync_waits_.contains(id)) {",
    ],
    "bridge.cpp": ["if (!transition::live_key(current,current && found->second.ending)) return nullptr;"],
    "events.cpp": [
        'if (transition::mismatch(name.starts_with("rutis/"),declared,declared && events.at(name).at("mode")!=mode)) {',
        "if (!transition::matches(l.prefix,name.starts_with(l.name),l.name==name) || !visible(l)) continue;",
    ],
    "core.cpp": [
        "if (!transition::start(life->busy) || life->jobs.empty()) return;",
        "if (transition::fire(!life->cancelled->load(),cancelled->load())) (*fn)();",
        "return life && life->alive && !life->parked && !life->closing;",
        "if (old.life && old.spec.state_family==p.state_family && "
        "!transition::stage(!old.life->closing,old.life->busy,!old.life->jobs.empty())) throw detail::StateBusy(p.id);",
    ],
    "module_graph.inc": ["if (!transition::publish_graph(next.is_object(),next.size()==nodes.size()))"],
    "remote.cpp": ["if (!transition::fresh(version,previous.version)) return nullptr;"],
    "links.cpp": ["if (nodes.revoked.contains({route,endpoint})) { result.stream->close_session(4003);"],
}


def flat(s):
    return " ".join(s.split())


def sites():
    for name, fragments in SITES.items():
        data = (SRC/name).read_text(encoding="utf8")
        code = flat(re.sub(r"//[^\n]*|/\*.*?\*/", "", data, flags=re.S))
        for fragment in fragments:
            require(code.count(fragment) == 1, "review call site "+name+" "+fragment)
    data = (SRC/"session.cpp").read_text(encoding="utf8")
    expired = data.split("void Session::expire_calls()", 1)[1].split("\n}", 1)[0]
    require(expired.index("outgoing_.erase(it)") < expired.index("cancelled_.insert(id)") <
            expired.index('send({{"op","cancel"'), "cancel re-entry before detachment")
    for func, erase, finish in [("advance", "outgoing_.erase(id)", "state.sink.finish("),
                                ("expire_calls", "outgoing_.erase(it)", "finish(nullptr,")]:
        body = data.split("void Session::"+func+"(", 1)[1].split("\n}", 1)[0]
        require(body.count(finish) == 1 and body.index(erase) < body.index(finish),
                "unsettled or repeated callback "+func)


class Expression:
    """Read the entire boolean expression. Unknown tokens have no default."""
    def __init__(self, text, names):
        self.words = re.findall(r"&&|\|\||\w+|[^\s]", text)[::-1]
        self.names = names

    def take(self, token):
        if not self.words or self.words[-1] != token:
            return False
        self.words.pop()
        return True

    def primary(self):
        if self.take("!"):
            return "(!"+self.primary()+")"
        if self.take("("):
            item = self.conditional()
            require(self.take(")"), "unclosed expression")
            return item
        require(self.words and self.words[-1] in self.names, "unsupported decision term "+str(self.words[-3:]))
        return "p"+str(self.names.index(self.words.pop()))

    def conjunction(self):
        value = self.primary()
        while self.take("&&"):
            value = "("+value+" && "+self.primary()+")"
        return value

    def conditional(self):
        value = self.conjunction()
        while self.take("||"):
            value = "("+value+" || "+self.conjunction()+")"
        if self.take("?"):
            yes = self.conditional()
            require(self.take(":"), "conditional without alternative")
            return "(if "+value+" then "+yes+" else "+self.conditional()+")"
        return value

    def read(self):
        term = self.conditional()
        require(not self.words, "trailing decision tokens "+str(self.words[-3:]))
        return term


def read_header(source):
    code = flat(re.sub(r"//[^\n]*", "", source))
    prefix = "#pragma once namespace rutis::transition { "
    require(code.startswith(prefix) and code.endswith(" }"), "unsupported decision header")
    code = code[len(prefix):-2]
    rows = {}
    while code:
        m = re.match(r"constexpr bool (\w+)\(([^()]*)\) \{ return ([^;{}]+); \}", code)
        require(m and m[1] not in rows, "unsupported decision definition "+code[:80])
        name, args, body = m.groups()
        code = code[m.end():].lstrip()
        if name == "fresh":
            require(args == "unsigned long long incoming,unsigned long long seen", "epoch inputs")
            require(body in ("incoming > seen", "incoming >= seen", "incoming < seen", "incoming <= seen"),
                    "epoch comparison")
            rows[name] = ("(incoming seen : Nat)", "decide ("+body+")")
        else:
            parts = args.split(",")
            require(all(re.fullmatch(r"bool \w+", part) for part in parts), "expected boolean inputs")
            names = [a.split()[1] for a in parts]
            require(len(set(names)) == len(names), "duplicate decision input")
            rows[name] = ("("+" ".join("p"+str(i) for i in range(len(parts)))+" : Bool)",
                          Expression(body, names).read())
    return rows


def operator(module, action):
    folder = ROOT/"specs" if "/" in module else HERE
    text = (folder/(module+".tla")).read_text(encoding="utf8")
    text = re.sub(r"\\\*[^\n]*|\(\*.*?\*\)", "", text, flags=re.S)
    match = re.search(r"^"+re.escape(action)+r"(?:\([^\n]*?\))? *== *(.*?)(?=^\w+.*?==|^====|\Z)",
                      text, re.M | re.S)
    require(match, f"no operator {module}.{action}")
    return flat(match[1])


# Exact formulas and observations at the specified branch. Mutations are
# instantiated with "none". In particular a cancelled worker remains busy.
# Args are positional, the order of the C++ inputs is part of the binding.
# Each atom on the TLA side has a declarative Lean interpretation.
CLAUSES = [
    ("CallCompletion", "Deliver", r"open /\ pending", "deliver",
     {"open":"p0", "pending":"p1"}),
    ("CallCompletion", "Cancel", r"open /\ pending", "deliver",
     {"open":"p0", "pending":"p1"}),
    ("CallCompletion", "Late", r"open /\ tombstone", "late",
     {"open":"p0", "tombstone":"p1"}),
    ("CallCompletion", "Ack", r"open /\ tombstone", "late",
     {"open":"p0", "tombstone":"p1"}),
    ("NativeTransaction", "Stage",
     r'phase = "live" /\ (busy = {} \/ Mutation = "busy" \/ (Mutation = "cancel" /\ busy \subseteq cancelled))', "stage",
     {'phase = "live"':"p0", "busy = {}":"(!(p1 || p2))", 'Mutation = "busy"':"false",
      'Mutation = "cancel"':"false", r"busy \subseteq cancelled":"p3"}),
    ("ModuleReload", "Start", "calls[w] = 0", "start", {"calls[w] = 0":"(!p0)"}),
    ("GraphMigration", "Publish", r'phase = "build" /\ \A n \in Nodes : pending[n] \in Nodes', "publish_graph",
     {'phase = "build"':"p0", r"\A n \in Nodes : pending[n] \in Nodes":"p1"}),
    ("managed-timers/ManagedTimers", "TimerFire", r'~cancelled /\ rowState = "active"', "fire",
     {"cancelled":"p1", 'rowState = "active"':"p0"}),
    ("event-close/CloseAdmission", "Start",
     r'e \in exists /\ e \notin cleaned /\ e \notin closing /\ (Mutation = "ignoresMarker" \/ e \notin marked)',
     "visible", {r"e \in exists":"p0", r"e \notin cleaned":"p1", r"e \notin closing":"(!p3)",
                 'Mutation = "ignoresMarker"':"false", r"e \notin marked":"(!(p2 || p3))"}),
    ("event-mode-catalog/EventModeCatalog", "CheckCatalog",
     r'~dFw[d] /\ dEvent[d] = "msg" /\ activeMode # "none" /\ dMode[d] # activeMode', "mismatch",
     {"dFw[d]":"p0", 'dEvent[d] = "msg"':"p1", 'activeMode # "none"':"p2", "dMode[d] # activeMode":"p3"}),
    ("events/EventsTable", "EntryMatches",
     r"IF e = HostPrefixEntry THEN IsPrefixOf(PrefixText, name) ELSE IF e = HostEntry \/ e \in Entries THEN name = EventName ELSE FALSE",
     "matches", {"e = HostPrefixEntry":"p0", "IsPrefixOf(PrefixText, name)":"p1",
                 r"e = HostEntry \/ e \in Entries":"(!p0)", "name = EventName":"p2", "FALSE":"false"}),
    ("row-lifecycle/RowLifecycle", "LiveKey", r'hkey[RowOf(k)] = k /\ hrow[RowOf(k)] \in {"loading", "loaded"}',
     "live_key", {"hkey[RowOf(k)] = k":"p0", r'hrow[RowOf(k)] \in {"loading", "loaded"}':"(!p1)"}),
    ("remote-lease/AccessPoint", "Join", r'Id(k) \in revoked /\ Mutation /= "revokeInstalls"', "refused",
     {r"Id(k) \in revoked":"p0", 'Mutation /= "revokeInstalls"':"true"}),
]


def translate(formula, atoms):
    for text, term in sorted(atoms.items(), key=lambda kv: -len(kv[0])):
        require(text in formula, "unused observation "+text)
        formula = formula.replace(text, term)
    formula = formula.replace("/\\", "&&").replace("\\/", "||").replace("~", "!")
    formula = formula.replace("IF ", "if ").replace("THEN ", "then ").replace("ELSE ", "else ")
    return formula


def decisions(source=None):
    sites()
    functions = read_header(source if source is not None else (SRC/"transition.hpp").read_text(encoding="utf8"))
    # Context::active must keep left-to-right short-circuiting of atomic loads.
    active = (SRC/"core.cpp").read_text(encoding="utf8").split("bool Context::active() const {", 1)[1]
    expr = active.split("return ", 1)[1].split(";", 1)[0].replace("life->", "")
    functions["visible"] = ("(p0 p1 p2 p3 : Bool)", Expression(expr, ["life","alive","parked","closing"]).read())
    require(functions.keys() == ({c[3] for c in CLAUSES} - {"refused"}) | {"fresh"}, "unproved decision")
    out = ["namespace Host"]
    for name, (signature, body) in functions.items():
        out.append(f"def «{name}» {signature} : Bool := {body}")
    out.append("end Host")
    ids = []
    for model, action, formula, cpp, atoms in CLAUSES:
        text = operator(model, action)
        require(formula in text, "changed formula "+model+"."+action)
        if "/" not in model:
            require(text.startswith("/\\ "+formula+" /\\"), "new precondition "+model+"."+action)
        elif cpp in ("matches","live_key"):
            require(text == formula, "extra guard in "+action)
        name = model.split("/")[-1]+"_"+action
        ids.append(name)
        signature = "(p0 : Bool)" if cpp == "refused" else functions[cpp][0]
        params = signature[1:].split(" :")[0].split()
        args = " ".join(params)
        if cpp == "stage":
            params.append("p3")
        if cpp == "mismatch":
            params.append("p3")
            args = "p0 (p1 && p2) ((p1 && p2) && p3)"
        actual = "p0" if cpp == "refused" else "Host."+cpp+" "+args
        expected = translate(formula, atoms)
        out.append(f"theorem {name} : ∀ {' '.join(params)} : Bool, ({actual}) = ({expected}) := by decide")
    require(r"m.version <= seen" in operator("peer-rows/PeerServices", "Deliver"), "stale version guard")
    out.append("""theorem PeerServices_Deliver (incoming seen : Nat) :
    Host.fresh incoming seen = true ↔ ¬ incoming ≤ seen := by
  simp [Host.fresh]
  <;> omega""")
    ids.append("PeerServices_Deliver")
    require(operator("cross-runtime-sync/CrossRuntimeSync","PathRelated") ==
            r'\E w \in Waits(r) : InSeq(<<"node", w>>, path)', "path relation changed")
    ids.append("pathRelated")
    # The reader admits well-formed replies addressed to this ticket only.
    live = operator("call-lifecycle/CallLifecycle", "ADeliverLive")
    require(live.startswith(r'/\ ~aclosed /\ ablock = <<>> /\ toA /= <<>> /\ LET f == Head(toA) IN '
                            r'/\ f[1] \in {"return", "throw"} /\ aid[d] = f[3] /\ acall[d] = "waiting" /\ '),
            "changed live reply guard")
    out.append("""theorem CallLifecycle_ADeliverLive :
    ∀ closed waiting : Bool, Host.deliver (!closed) waiting = (waiting && !closed) := by decide""")
    ids.append("CallLifecycle_ADeliverLive")
    out += ["#print axioms "+name for name in ids]
    return "\n".join(out), ids


def table_proof(source=None):
    # Reify ordered map edits up to the first externally visible operation,
    # independently of the simultaneous primed assignments in the model.
    if source is None:
        source = (SRC/"session.cpp").read_text(encoding="utf8")
    code = flat(re.sub(r"//[^\n]*|/\*.*?\*/", "", source, flags=re.S))
    points = {
        "deliver": ("void Session::advance(", "if (state.release) send("),
        "cancel": ("void Session::expire_calls()", 'send({{"op","cancel"},{"id",id}})'),
        "late": ("if (transition::late(", 'if (op=="return")'),
    }
    edits = {}
    names = {"outgoing_.erase(id);":".detach", "outgoing_.erase(it);":".detach",
             "cancelled_.insert(id);":".remember", "cancelled_.erase(id);":".forget"}
    for signal, (begin, end) in points.items():
        require(code.count(begin) == 1, "missing decision point "+signal)
        segment = code.split(begin, 1)[1].split(end, 1)
        require(len(segment) == 2 and "send(" not in segment[0], "changed observation boundary")
        operations = re.findall(r"\b(?:outgoing_|cancelled_)\.\w+\([^()]*\);", segment[0])
        operations = [op for op in operations if op not in ("outgoing_.begin();", "outgoing_.end();")]
        require(set(operations) <= names.keys(), "unmodelled session update "+str(operations))
        edits[signal] = "["+",".join(names[op] for op in operations)+"]"
    edits["ack"] = edits["late"]
    actions, effects = [], []
    for signal in ("deliver","cancel","late","ack"):
        op = operator("CallCompletion", signal.capitalize())
        guard = "pending" if signal in ("deliver","cancel") else "tombstone"
        require(op.startswith("/\\ open /\\ "+guard+" /\\"), "terminal precondition changed")
        unchanged = re.search(r"UNCHANGED <<([^>]*)>>", op)[1].split(",")
        values = []
        for name in ("pending", "tombstone"):
            assigns = re.findall(r"\b"+name+r"' = (TRUE|FALSE)\b", op)
            require(len(assigns)+int(name in unchanged) == 1, "missing or conflicting primed value")
            values.append(assigns[0].lower() if assigns else "s."+name)
        actions.append(f"  | .{signal} => if s.{guard} then some ⟨{', '.join(values)}⟩ else none")
        effects.append(f"  | .{signal} => {edits[signal]}")
    return """
def model : Action := fun s ev =>
  if s.pending && s.tombstone then none else match ev with
""" + "\n".join(actions) + """

def writes : Signal → List Edit
""" + "\n".join(effects) + """

def implementation : Action := fun s ev =>
  let admitted := match ev with
    | .deliver => Host.deliver true s.pending
    | .cancel => s.pending
    | .late | .ack => Host.late true s.tombstone
  if s.pending && s.tombstone then none else if admitted then some ((writes ev).foldl Ticket.edit s) else none

theorem atomicTicket (s : Ticket) (e : Signal) : implementation s e = model s e := by
  rcases s with ⟨p,t⟩
  cases e <;> cases p <;> cases t <;> rfl

theorem exclusiveAfterSignal (s : Ticket) (e : Signal) (next : Ticket)
    (h : implementation s e = some next) : next.pending = false := by
  rw [atomicTicket] at h
  rcases s with ⟨p,t⟩
  cases e <;> cases p <;> cases t <;> simp [model] at h <;> subst next <;> rfl

theorem allTickets {α : Type} [DecidableEq α] (s : Table α) (history : List (α × Signal)) :
    execute implementation s history = execute model s history :=
  sameTables atomicTicket s history

theorem inlineAck :
    ((implementation ⟨true,false⟩ .cancel).bind fun t => implementation t .ack) =
      some ⟨false,false⟩ := by rfl

#print axioms exclusiveAfterSignal
#print axioms allTickets
#print axioms inlineAck
"""
