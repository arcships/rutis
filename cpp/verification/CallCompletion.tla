----------------------- MODULE CallCompletion -----------------------
EXTENDS Naturals
CONSTANT Mutation
\* A ticket, a possible late wire result carrying a grant, and a user callback.
VARIABLES pending, tombstone, open, callback, settled, replied, released
vars == <<pending,tombstone,open,callback,settled,replied,released>>
Init == /\ pending = TRUE /\ open = TRUE /\ tombstone = FALSE /\ callback = "idle"
        /\ settled = 0 /\ replied = FALSE /\ released = FALSE
Deliver == /\ open /\ pending
           /\ pending' = FALSE /\ replied' = TRUE /\ released' = TRUE /\ callback' = "running"
           /\ settled' = settled + 1 /\ UNCHANGED <<open,tombstone>>
Cancel == /\ open /\ pending
          /\ pending' = FALSE /\ tombstone' = TRUE /\ callback' = "running"
          /\ settled' = settled + 1 /\ UNCHANGED <<open,replied,released>>
Late == /\ open /\ tombstone /\ tombstone' = FALSE /\ replied' = TRUE
        /\ released' = (Mutation # "leak")
        /\ settled' = IF Mutation = "late" THEN settled + 1 ELSE settled
        /\ UNCHANGED <<pending,open,callback>>
Ack == /\ open /\ tombstone /\ tombstone' = FALSE
       /\ UNCHANGED <<pending,open,callback,settled,replied,released>>
Close == /\ open /\ open' = FALSE /\ pending' = FALSE
         /\ tombstone' = (Mutation = "keep" /\ tombstone)
         /\ settled' = IF pending THEN settled + 1 ELSE settled
         /\ callback' = IF pending THEN "running" ELSE callback
         /\ UNCHANGED <<replied,released>>
Complete == /\ callback = "running" /\ callback' \in {"done","threw"}
            /\ settled' = IF Mutation = "retry" /\ callback' = "threw" THEN settled + 1 ELSE settled
            /\ UNCHANGED <<pending,tombstone,open,replied,released>>
Next == \/ Deliver \/ Cancel \/ Late \/ Ack \/ Close \/ Complete
        \/ /\ ~open /\ callback # "running" /\ UNCHANGED vars
Once == settled <= 1
Closed == ~open => (~pending /\ ~tombstone)
Grant == replied => released
RemovedBeforeCallback == callback # "idle" => ~pending
=======================================================================
