---------------------- MODULE ModuleReload ----------------------
EXTENDS Integers, FiniteSets

CONSTANTS MaxImages, Workers
Images == 1..MaxImages
VARIABLES top, current, pending, resident, rejected, calls
vars == <<top, current, pending, resident, rejected, calls>>
Pinned == {calls[w] : w \in Workers} \ {0}

Init == /\ top = 1 /\ current = 1 /\ pending = 0
        /\ resident = {1} /\ rejected = {}
        /\ calls = [w \in Workers |-> 0]

Start(w) == /\ calls[w] = 0
            /\ calls' = [calls EXCEPT ![w] = current]
            /\ UNCHANGED <<top, current, pending, resident, rejected>>
Finish(w) == /\ calls[w] # 0
             /\ calls' = [calls EXCEPT ![w] = 0]
             /\ UNCHANGED <<top, current, pending, resident, rejected>>

Prepare == /\ top < MaxImages /\ pending = 0
           /\ top' = top + 1 /\ pending' = top'
           /\ resident' = resident \cup {pending'}
           /\ UNCHANGED <<current, rejected, calls>>
Commit == /\ pending # 0
          /\ current' = pending /\ pending' = 0
          /\ UNCHANGED <<top, resident, rejected, calls>>
Fail == /\ pending # 0
        /\ rejected' = rejected \cup {pending} /\ pending' = 0
        /\ UNCHANGED <<top, resident, current, calls>>
Drop(i) == /\ i \in resident /\ i # current /\ i # pending
           /\ i \notin Pinned
           /\ resident' = resident \ {i}
           /\ UNCHANGED <<top, current, pending, rejected, calls>>

Next == Prepare \/ Commit \/ Fail \/ (\E i \in Images : Drop(i))
        \/ (\E w \in Workers : Start(w) \/ Finish(w))

Live == /\ current \in resident /\ Pinned \subseteq resident
        /\ resident \subseteq 1..top /\ top \in Images
        /\ pending = 0 \/ (pending \in resident /\ pending > current)
Isolated == ({current} \cup Pinned) \cap (rejected \cup {pending}) = {}
Stable == [][(current' # current) => (pending # 0 /\ current' = pending)]_vars
==================================================================
