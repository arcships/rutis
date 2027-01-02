------------------ MODULE GraphMigration ------------------
EXTENDS Integers, FiniteSets
CONSTANT Nodes
VARIABLES links, phase, pending, active, bad, reader, seen
vars == <<phase, pending, active, bad, reader, seen>>
Graphs == [Nodes -> Nodes]
NoGraph == [n \in Nodes |-> 0]
Init == /\ phase = "idle" /\ pending = NoGraph
        /\ active = 1 /\ bad = FALSE /\ reader = 0 /\ seen = {}
        /\ links \in Graphs
allVars == <<vars,links>>
Prepare == /\ phase = "idle" /\ phase' = "build"
           /\ UNCHANGED <<pending,active,bad,reader,seen>>
Copy(n) == /\ phase = "build" /\ pending[n] = 0
           /\ pending' = [pending EXCEPT ![n] = links[n]]
           /\ UNCHANGED <<phase,active,bad,reader,seen>>
Fail == /\ phase = "build" /\ bad' = TRUE /\ phase' = "aborted"
        /\ pending' = NoGraph /\ UNCHANGED <<active,reader,seen>>
Publish == /\ phase = "build" /\ \A n \in Nodes : pending[n] \in Nodes
           /\ phase' = "done" /\ active' = 2
           /\ UNCHANGED <<pending,bad,reader,seen>>
Read == /\ reader = 0 /\ reader' = active
        /\ UNCHANGED <<pending,active,phase,bad,seen>>
Observe(n) == /\ reader # 0 /\ n \notin seen
              /\ seen' = seen \cup {n}
              /\ UNCHANGED <<phase,pending,active,reader,bad>>
Next == /\ UNCHANGED links
        /\ \/ Prepare \/ Read \/ Fail \/ Publish
           \/ \E n \in Nodes : Copy(n) \/ Observe(n)
           \/ /\ phase \in {"done","aborted"} /\ seen = Nodes /\ UNCHANGED vars
Atomic == /\ active \in {1,2} /\ (active = 2 <=> phase = "done")
          /\ (bad => active = 1 /\ pending = NoGraph)
          /\ (active = 2 => pending = links)
Pinned == /\ reader <= active
          /\ \A n \in seen : (IF reader = 1 THEN links ELSE pending)[n] = links[n]
============================================================
