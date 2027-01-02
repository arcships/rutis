---------------------- MODULE NativeTransaction ----------------------
EXTENDS Naturals, FiniteSets
CONSTANTS Writers, Mutation
\* A stateful row and an independent row share the owner loop. Writers are
\* accepted at most once. Cancellation can settle before native work exits.
VARIABLES phase, busy, started, cancelled, durable, staged, applied, version,
          cleaned, sibling
vars == <<phase, busy, started, cancelled, durable, staged, applied, version,
          cleaned, sibling>>

Init == /\ phase = "live" /\ version = 1 /\ busy = {} /\ started = {}
        /\ cancelled = {} /\ durable = {} /\ staged = {} /\ applied = {}
        /\ cleaned = FALSE /\ sibling = 0

Admit(w) == /\ phase = "live" /\ w \notin started
            /\ started' = started \cup {w} /\ busy' = busy \cup {w}
            /\ UNCHANGED <<phase,cancelled,durable,staged,applied,version,cleaned,sibling>>
Cancel(w) == /\ w \in busy \ cancelled
             /\ cancelled' = cancelled \cup {w}
             /\ UNCHANGED <<phase,busy,started,durable,staged,applied,version,cleaned,sibling>>
Finish(w) == /\ w \in busy
             /\ busy' = busy \ {w}
             /\ applied' = applied \cup {w} /\ durable' = durable \cup {w}
             /\ UNCHANGED <<phase,started,cancelled,staged,version,cleaned,sibling>>
Stage == /\ phase = "live"
         /\ (busy = {} \/ Mutation = "busy" \/ (Mutation = "cancel" /\ busy \subseteq cancelled))
         /\ staged' = durable /\ phase' = "preparing"
         /\ UNCHANGED <<busy,started,cancelled,durable,applied,version,cleaned,sibling>>
Validate == /\ phase = "preparing" /\ phase' = "checked"
            /\ UNCHANGED <<busy,started,cancelled,durable,staged,applied,version,cleaned,sibling>>
Reject == /\ phase \in {"preparing","checked"} /\ phase' = "failed"
          /\ version' = IF Mutation = "publishRejected" THEN 2 ELSE 1
          /\ staged' = {} /\ UNCHANGED <<busy,started,cancelled,durable,applied,cleaned,sibling>>
Publish == /\ phase = "checked" /\ phase' = "published" /\ version' = 2
           /\ durable' = IF Mutation = "discard" THEN {} ELSE staged
           /\ UNCHANGED <<busy,started,cancelled,staged,applied,cleaned,sibling>>
Retire == /\ (phase = "published" \/ (Mutation = "early" /\ phase = "preparing"))
          /\ ~cleaned /\ cleaned' = TRUE
          /\ UNCHANGED <<phase,busy,started,cancelled,durable,staged,applied,version,sibling>>
Independent == /\ sibling = 0 /\ sibling' = 1
               /\ UNCHANGED <<phase,busy,started,cancelled,durable,staged,applied,version,cleaned>>
Next == \/ \E w \in Writers : Admit(w) \/ Cancel(w) \/ Finish(w)
        \/ Stage \/ Validate \/ Reject \/ Publish \/ Retire \/ Independent
        \/ /\ phase \in {"failed","published"} /\ UNCHANGED vars
Drained == phase # "live" => busy = {}
Atomic == (version = 2) <=> (phase = "published")
NoLostWrite == durable = applied
CleanAfterCommit == cleaned => (phase = "published" /\ busy = {})
SiblingProgress == (sibling = 0) => ENABLED Independent
========================================================================
