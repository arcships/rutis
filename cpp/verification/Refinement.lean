import Std

/- The finite graph certificate is checked by the Lean kernel. Its inputs
   are canonical *full* state keys and edges, never TLC fingerprints or
   hashes. The enumerators, parser and the observation maps are trusted.
   Next is unlabelled; this is safety semantics without fairness. -/
namespace Rutis.Refinement

structure System where
  roots : String
  edges : String

def Initial (g : System) (s : String) := s ∈ g.roots.splitOn "\n"
def Step (g : System) (s t : String) := (s ++ " " ++ t) ∈ g.edges.splitOn "\n"

inductive Prefix (g : System) : String → List String → Prop where
  | stop (s) : Prefix g s []
  | next {s t rest} : Step g s t → Prefix g t rest → Prefix g s (t :: rest)

def Runs (g : System) (s : String) (rest : List String) := Initial g s ∧ Prefix g s rest

def Behavior (g : System) (trace : Nat → String) :=
  Initial g (trace 0) ∧ ∀ i, Step g (trace i) (trace (i+1)) ∨ trace (i+1) = trace i

structure Same (a b : System) : Prop where
  init : ∀ s, Initial a s ↔ Initial b s
  next : ∀ s t, Step a s t ↔ Step b s t

theorem Same.prefix {a b : System} (h : Same a b) (s : String) (xs : List String) :
    Prefix a s xs ↔ Prefix b s xs := by
  induction xs generalizing s with
  | nil => exact ⟨fun _ => .stop _,fun _ => .stop _⟩
  | cons t rest ih =>
    constructor
    · intro hp
      cases hp with
      | next hs hr => exact .next ((h.next s t).mp hs) ((ih t).mp hr)
    · intro hp
      cases hp with
      | next hs hr => exact .next ((h.next s t).mpr hs) ((ih t).mpr hr)

theorem Same.allRuns {a b : System} (h : Same a b) :
    (∀ s xs, Runs a s xs ↔ Runs b s xs) ∧
    (∀ t, Behavior a t ↔ Behavior b t) := by
  constructor
  · intro s xs
    exact and_congr (h.init s) (h.prefix s xs)
  · intro t
    exact and_congr (h.init _) (forall_congr' fun i => or_congr (h.next _ _) Iff.rfl)

-- The runtime searches path positions for a waiting call. PathRelated in
-- CrossRuntimeSync quantifies over waiting calls first. Keys are already
-- session-qualified and the frame has been decoded.
theorem pathRelated {α : Type} [DecidableEq α] (waits path : List α) :
    path.any (fun key => waits.contains key) = true ↔
    ∃ key ∈ waits, key ∈ path := by
  simp only [List.any_eq_true, List.contains_iff_mem]
  exact ⟨fun ⟨k,p,w⟩ => ⟨k,w,p⟩, fun ⟨k,w,p⟩ => ⟨k,p,w⟩⟩

private theorem sizeBound {α : Type} [DecidableEq α] (xs ys : List α)
    (nodup : xs.Nodup) (included : xs ⊆ ys) : xs.length ≤ ys.length := by
  induction xs generalizing ys with
  | nil => simp
  | cons x xs ih =>
    obtain ⟨fresh,rest⟩ := List.nodup_cons.mp nodup
    have mem := included (List.mem_cons_self (a := x) (l := xs))
    have sub : xs ⊆ ys.erase x := by
      intro a ha
      have ne : a ≠ x := by rintro rfl; exact fresh ha
      exact (List.mem_erase_of_ne ne).mpr (included (List.mem_cons_of_mem _ ha))
    have bound := ih _ rest sub
    rw [List.length_erase_of_mem mem] at bound
    have pos := List.length_pos_of_mem mem
    simp only [List.length_cons]
    omega

-- A graph builder only emits existing keys. Equal sizes imply that every
-- old node was visited when both maps have unique keys.
theorem completeDomain {α : Type} [DecidableEq α] (source built : List α)
    (unique : built.Nodup) (sub : built ⊆ source) (size : built.length = source.length) :
    ∀ x ∈ source, x ∈ built := by
  intro x hx
  by_cases h : x ∈ built
  · exact h
  · have nd : (x :: built).Nodup := List.nodup_cons.mpr ⟨h, unique⟩
    have inc : x :: built ⊆ source := by
      intro y hy
      rcases List.mem_cons.mp hy with rfl | hy
      · exact hx
      · exact sub hy
    have bound := sizeBound _ _ nd inc
    simp [size] at bound
    omega

-- Projection of the open-session tables. An input denotes an admitted
-- terminal signal for one generation-qualified ID. Prefixes stop at the
-- first externally observable call, including a reentrant transport send.
inductive Signal where
  | deliver | cancel | late | ack
inductive Edit where
  | detach | remember | forget

structure Ticket where
  pending : Bool
  tombstone : Bool
  deriving DecidableEq

def Ticket.edit (s : Ticket) : Edit → Ticket
  | .detach => {s with pending := false}
  | .remember => {s with tombstone := true}
  | .forget => {s with tombstone := false}

abbrev Action := Ticket → Signal → Option Ticket
abbrev Table (α : Type) := α → Ticket

-- Unknown, malformed or inadmissible inputs are outside this relation.
-- In particular a closed connection is modelled by the finite certificate.
def execute {α : Type} [DecidableEq α] (step : Action)
    (s : Table α) : List (α × Signal) → Option (Table α)
  | [] => some s
  | (k,e) :: rest => match step (s k) e with
    | none => none
    | some next => execute step (fun j => if j = k then next else s j) rest

theorem sameTables {α : Type} [DecidableEq α] {impl spec : Action}
    (ok : ∀ t e, impl t e = spec t e) (s : Table α) (history : List (α × Signal)) :
    execute impl s history = execute spec s history := by
  induction history generalizing s with
  | nil => rfl
  | cons pair rest ih =>
    rcases pair with ⟨k,e⟩
    rw [execute,execute,ok]
    cases spec (s k) e with
    | none => rfl
    | some next => exact ih _

-- A blocked worker still belongs to the busy set even when every call
-- has been cancelled. Partitioning that set into workers and queued jobs
-- loses no information about emptiness.
theorem drained {α : Type} (workers queued : List α) :
    workers ++ queued = [] ↔ workers = [] ∧ queued = [] := by simp

end Rutis.Refinement
