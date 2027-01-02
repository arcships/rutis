import Std

/- Normalized judgments shared by FTLC and the Rutis module host. All range
   endpoints are checked before they enter the unsigned comparison language. -/
namespace Rutis
inductive Arg where
  | a | b | c | d | n (value : Nat)
inductive Test where
  | eq (x y : Arg) | lt (x y : Arg)
  | both (x y : Test) | either (x y : Test)
open Arg Test
structure Inputs where
  a : Nat
  b : Nat
  c : Nat
  d : Nat

def get (i : Inputs) : Arg → Nat
  | .a => i.a | .b => i.b | .c => i.c | .d => i.d | .n x => x
def run (i : Inputs) : Test → Bool
  | eq x y => get i x == get i y
  | lt x y => decide (get i x < get i y)
  | both x y => run i x && run i y
  | either x y => run i x || run i y

-- Storage identity is checked by the front end. Intervals are half-open.
def overlap := both (lt a d) (lt c b)
def covers := both (either (lt a c) (eq a c)) (either (lt d b) (eq d b))
def outlives := lt a b
def escapes := both (eq a (n 1)) (eq b (n 1))
-- Value kind 0 is unknown and needs a runtime check. Decimal accepts integers.
def accepts := either (eq a b) (both (eq a (n 4)) (eq b (n 3)))
def deferred := either (eq b (n 0)) accepts
def reusable := both (eq a (n 1)) (both (eq b (n 1)) (both (eq c (n 0)) (eq d (n 1))))
def linked := both (eq a (n 1)) (eq b (n 1))
def pick := either (both (eq a (n 1)) (eq b (n 0))) (both (eq a (n 0)) (eq b (n 1)))
def unique := both (eq a (n 0)) (eq b (n 0))

theorem overlap_iff (l h u v : Nat) (lh : l < h) (uv : u < v) :
    run ⟨l,h,u,v⟩ overlap ↔ ∃ x, l ≤ x ∧ x < h ∧ u ≤ x ∧ x < v := by
  simp [overlap, run, get]
  constructor
  · intro pair
    exact ⟨max l u, by omega⟩
  · rintro ⟨x, hx⟩
    omega

theorem restored (l h u v x : Nat) (h₁ : run ⟨l,h,u,v⟩ covers)
    (h₂ : u ≤ x ∧ x < v) : l ≤ x ∧ x < h := by
  simp [covers,run,get] at h₁
  omega

structure Place where
  base : Nat
  lo : Nat
  hi : Nat

def conflict (p q : Place) : Bool :=
  p.base == q.base && run ⟨p.lo,p.hi,q.lo,q.hi⟩ overlap
def project (p : Place) (offset : Nat) : Place :=
  ⟨p.base,p.lo + offset,p.hi + offset⟩
theorem throughCall (p q : Place) (off : Nat) :
    conflict (project p off) (project q off) = conflict p q := by
  simp [conflict,project,overlap,run,get]

def canRead (moved : List Place) (p : Place) := !(moved.any (conflict p))
theorem afterMove (p q : Place) (xs : List Place) (h : conflict p q) :
    canRead (q :: xs) p = false := by simp [canRead,h]
theorem joinSafe (p : Place) (xs ys : List Place) :
    canRead (xs ++ ys) p = (canRead xs p && canRead ys p) := by
  simp [canRead,List.any_append]
-- Arguments map to the caller's storage. Compose any finite chain of
-- subobject projections, then check reads against all accumulated moves.
def through (p : Place) (calls : List Nat) := calls.foldl project p
theorem throughChain (p q : Place) (calls : List Nat) :
    conflict (through p calls) (through q calls) = conflict p q := by
  induction calls generalizing p q with
  | nil => rfl
  | cons off rest ih =>
    change conflict (through (project p off) rest) (through (project q off) rest) = _
    rw [ih,throughCall]

theorem movedViaCallee (p q : Place) (calls : List Nat) (xs : List Place)
    (h : conflict p q) :
    canRead (through q calls :: xs) (through p calls) = false :=
  afterMove _ _ _ (by rw [throughChain]; exact h)

def write (dst : Place) (xs : List Place) := xs.filter (fun src =>
  !(dst.base == src.base && run ⟨dst.lo,dst.hi,src.lo,src.hi⟩ covers))
theorem writeKeepsUncovered (dst src : Place) (xs : List Place) (mem : src ∈ xs)
    (x : Nat) (inside : src.lo ≤ x ∧ x < src.hi)
    (outside : dst.base ≠ src.base ∨ x < dst.lo ∨ dst.hi ≤ x) : src ∈ write dst xs := by
  refine List.mem_filter.mpr ⟨mem,?_⟩
  simp [covers,run,get]
  omega

-- Higher frame numbers end first. A stored borrow must stay valid until
-- its destination dies, including indirect output and returned aggregates.
theorem safeStore (dst source : Nat) :
    run ⟨dst,source,0,0⟩ outlives = false ↔ source ≤ dst := by
  simp [outlives,run,get]
theorem nestedStore (dst via src : Nat)
    (p : run ⟨dst,via,0,0⟩ outlives = false)
    (q : run ⟨via,src,0,0⟩ outlives = false) :
    run ⟨dst,src,0,0⟩ outlives = false := by
  rw [safeStore] at *
  omega
theorem aggregateStore (dst x y : Nat) :
    run ⟨dst,max x y,0,0⟩ outlives = false ↔
      run ⟨dst,x,0,0⟩ outlives = false ∧ run ⟨dst,y,0,0⟩ outlives = false := by
  simp only [safeStore]
  omega

theorem cannotReturnLocal : run ⟨1,1,0,0⟩ escapes = true := by decide
theorem returnOrigin (borrow localOwner : Nat) :
    run ⟨borrow,localOwner,0,0⟩ escapes ↔ borrow = 1 ∧ localOwner = 1 := by
  simp [escapes,run,get]

theorem runtimeTyping (expected actual : Nat) :
    run ⟨expected,actual,0,0⟩ accepts ↔
    expected = actual ∨ (expected = 4 ∧ actual = 3) := by
  simp [accepts,run,get]
theorem knownType (expected actual : Nat) (known : actual ≠ 0) :
    run ⟨expected,actual,0,0⟩ deferred = run ⟨expected,actual,0,0⟩ accepts := by
  simp [deferred,run,get,known]

theorem checkedCall (expected observed actual : Nat)
    (sound : observed = 0 ∨ observed = actual) :
    (run ⟨expected,observed,0,0⟩ deferred && run ⟨expected,actual,0,0⟩ accepts) =
      run ⟨expected,actual,0,0⟩ accepts := by
  rcases sound with h | h
  · simp [deferred,run,get,h]
  · subst observed
    by_cases known : actual = 0
    · simp [deferred,run,get,known]
    · rw [knownType _ _ known];simp

-- Reuse assumes a deterministic backend on the complete normalized leaf key.
def incremental {K V : Type} [DecidableEq K] (compile : K → V) (old fresh : K)
    (value : V) (eligible refs abi : Nat) :=
  if run ⟨if fresh = old then 1 else 0,eligible,refs,abi⟩ reusable then value else compile fresh
theorem incremental_eq {K V : Type} [DecidableEq K] (compile : K → V)
    (old fresh : K) (value : V) (valid : value = compile old) (eligible refs abi : Nat) :
    incremental compile old fresh value eligible refs abi = compile fresh := by
  by_cases h : fresh = old
  · subst fresh
    simp [incremental,valid]
  · simp [incremental,h,reusable,run,get]
theorem noDependencies (same eligible refs abi : Nat)
    (ok : run ⟨same,eligible,refs,abi⟩ reusable) : refs = 0 ∧ abi = 1 := by
  simp [reusable,run,get] at ok
  exact ok.2.2

-- The cached entries are valid for the old keys. Uncached dependencies
-- are recompiled by the same function used by a clean build.
theorem allFunctions {K V : Type} [DecidableEq K] (compile : K → V)
    (old : K → K) (cache : K → V) (valid : ∀ k, cache k = compile (old k))
    (eligible refs abi : K → Nat) (ks : List K) :
    ks.map (fun k => incremental compile (old k) k (cache k) (eligible k) (refs k) (abi k)) =
      ks.map compile := by
  apply List.map_congr_left
  intro k _
  exact incremental_eq _ _ _ _ (valid k) _ _ _

-- Stable keys separate node identity and reference topology from payloads.
structure Node (α : Type) where
  id : Nat
  edges : List Nat
  data : α
def migrate {α β : Type} (f : α → β) (g : List (Node α)) : List (Node β) :=
  g.map (fun v => ⟨v.id,v.edges,f v.data⟩)
def topology {α : Type} (g : List (Node α)) := g.map (fun v => (v.id,v.edges))
theorem preservesTopology {α β : Type} (f : α → β) (g : List (Node α)) :
    topology (migrate f g) = topology g := by simp [topology,migrate,List.map_map,Function.comp_def]
def closedGraph (g : List (Nat × List Nat)) :=
  ∀ v ∈ g, ∀ k ∈ v.2, k ∈ g.map Prod.fst
theorem noDangling {α β : Type} (f : α → β) (g : List (Node α)) (h : closedGraph (topology g)) :
    closedGraph (topology (migrate f g)) := by rw [preservesTopology]; exact h
-- A fallible payload conversion may reject any node. The caller sees the
-- old graph on error. Successful reads by ID and all paths remain valid.
def stage {α β : Type} (convert : α → Option β) :
    List (Node α) → Option (List (Node β))
  | [] => some []
  | v :: vs => do
    let data ← convert v.data
    let rest ← stage convert vs
    pure (⟨v.id,v.edges,data⟩ :: rest)

theorem stageOK {α β : Type} (convert : α → Option β) (xs : List (Node α))
    (ys : List (Node β)) (ok : stage convert xs = some ys) : topology ys = topology xs := by
  induction xs generalizing ys with
  | nil => simp [stage] at ok; subst ys; rfl
  | cons v vs ih =>
    cases data : convert v.data with
    | none => simp [stage,data] at ok
    | some value =>
      cases rest : stage convert vs with
      | none => simp [stage,data,rest] at ok
      | some tail =>
        simp [stage,data,rest] at ok
        subst ys
        exact congrArg (List.cons (v.id,v.edges)) (ih tail rest)

theorem atomicGraph {α : Type} (convert : α → Option α) (xs : List (Node α)) :
    topology ((stage convert xs).getD xs) = topology xs := by
  cases ok : stage convert xs with
  | none => rfl
  | some ys => exact stageOK _ _ _ ok

theorem checkedLink (existsNode sameClass : Nat) :
    run ⟨existsNode,sameClass,0,0⟩ linked ↔ existsNode = 1 ∧ sameClass = 1 := by
  simp [linked,run,get]
theorem oneSource (present renamed : Nat) :
    run ⟨present,renamed,0,0⟩ pick ↔ (present = 1 ∧ renamed = 0) ∨ (present = 0 ∧ renamed = 1) := by
  simp [pick,run,get]
theorem noDuplicate (used declared : Nat) :
    run ⟨used,declared,0,0⟩ unique ↔ used = 0 ∧ declared = 0 := by
  simp [unique,run,get]

def arg : Arg → String
  | .a => "a" | .b => "b" | .c => "c" | .d => "d" | .n x => toString x ++ "ULL"
def render : Test → String
  | eq x y => "(" ++ arg x ++ " == " ++ arg y ++ ")"
  | lt x y => "(" ++ arg x ++ " < " ++ arg y ++ ")"
  | both x y => "(" ++ render x ++ " && " ++ render y ++ ")"
  | either x y => "(" ++ render x ++ " || " ++ render y ++ ")"
def emit (name : String) (t : Test) (four := false) :=
  "constexpr bool " ++ name ++ "(Word a, Word b" ++ (if four then ", Word c, Word d" else "") ++
  ") { return " ++ render t ++ "; }\n"
def header :=
  "// Generated by cpp/verification/Contracts.lean\n#pragma once\nnamespace rutis_checked {\nusing Word = unsigned long long;\n" ++
  emit "overlap" overlap true ++ emit "covers" covers true ++ emit "escapes" escapes ++ emit "outlives" outlives ++
  emit "accepts" accepts ++ emit "deferred" deferred ++ emit "reusable" reusable true ++
  emit "linked" linked ++ emit "pick" pick ++ emit "unique" unique ++ "}\n"
end Rutis

def main : IO Unit := IO.print Rutis.header
