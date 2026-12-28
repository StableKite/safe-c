-- Checking what follows an 'if' once per branch: 'if (b) c else d; e' runs exactly as
-- 'if (b) { c; e } else { d; e }', so a program is safe if the checker accepts it with any such tails copied.
import SafeC.CoreCall

namespace SafeC.Core

/-- `Split c c'`: `c'` is `c` with what follows some `if`s copied into both branches. -/
inductive Split : Cmd → Cmd → Prop
  | refl (c) : Split c c
  | seq {c c' d d'} : Split c c' → Split d d' → Split (.seq c d) (.seq c' d')
  | ite {b c c' d d'} : Split c c' → Split d d' → Split (.ite b c d) (.ite b c' d')
  | loop {b c c'} : Split c c' → Split (.while b c) (.while b c')
  | copy {b c d e c1 d1} : Split (.seq c e) c1 → Split (.seq d e) d1 →
      Split (.seq (.ite b c d) e) (.ite b c1 d1)

/-- Function by function, `P'` is `P` with some tails copied. -/
def SplitProg (P P' : Prog) : Prop :=
  ∀ i : Nat, (P[i]? = none ∧ P'[i]? = none) ∨
    ∃ f f', P[i]? = some f ∧ P'[i]? = some f' ∧ Split f.body f'.body

/-- What a call makes of its body's outcome. -/
def callOut (d : Dest) (s : S) : Out → Out
  | .ret s' v => .ok (assign d v { s with h := s'.h, orc := s'.orc })
  | .ok _ => .err
  | o => o

def frame (s : S) (args : List Nat) : S := ⟨s.h, argv s.env args, fun _ => false, s.orc⟩

def atom : Cmd → Bool
  | .seq .. | .ite .. | .while .. | .call .. => false
  | _ => true

/-- Finished runs without fuel; `k` bounds how deep calls nest. -/
inductive Big (P : Prog) : Nat → Cmd → S → Out → Prop
  | atom {k c s o} : atom c = true → o = exec P 1 c s → Big P k c s o
  | seqOk {k c d s s1 o} : Big P k c s (.ok s1) → Big P k d s1 o → Big P k (.seq c d) s o
  | seqStop {k c d s o} : Big P k c s o → (∀ s1, o ≠ .ok s1) → Big P k (.seq c d) s o
  | iteT {k b c d s o} : s.bs b = true → Big P k c s o → Big P k (.ite b c d) s o
  | iteF {k b c d s o} : s.bs b = false → Big P k d s o → Big P k (.ite b c d) s o
  | loopEnd {k b c s} : s.bs b = false → Big P k (.while b c) s (.ok s)
  | loopOk {k b c s s1 o} : s.bs b = true → Big P k c s (.ok s1) → Big P k (.while b c) s1 o →
      Big P k (.while b c) s o
  | loopStop {k b c s o} : s.bs b = true → Big P k c s o → (∀ s1, o ≠ .ok s1) → Big P k (.while b c) s o
  | callNone {k d m f args s} : P[f]? = none → Big P k (.call d m f args) s .err
  | call {k d m f args s fn o} : P[f]? = some fn → Big P k fn.body (frame s args) o →
      Big P (k + 1) (.call d m f args) s (callOut d s o)

theorem Big.up {P k c s o} (h : Big P k c s o) : ∀ j, k ≤ j → Big P j c s o := by
  induction h with
  | atom ha he => exact fun _ _ => .atom ha he
  | seqOk _ _ i1 i2 => exact fun j hj => .seqOk (i1 j hj) (i2 j hj)
  | seqStop _ hn i => exact fun j hj => .seqStop (i j hj) hn
  | iteT hb _ i => exact fun j hj => .iteT hb (i j hj)
  | iteF hb _ i => exact fun j hj => .iteF hb (i j hj)
  | loopEnd hb => exact fun _ _ => .loopEnd hb
  | loopOk hb _ _ i1 i2 => exact fun j hj => .loopOk hb (i1 j hj) (i2 j hj)
  | loopStop hb _ hn i => exact fun j hj => .loopStop hb (i j hj) hn
  | callNone hf => exact fun _ _ => .callNone hf
  | call hf _ i =>
    intro j hj
    obtain ⟨j', rfl⟩ : ∃ j', j = j' + 1 := ⟨j - 1, by omega⟩
    exact .call hf (i j' (by omega))

/-- A finished run is a `Big` run. -/
theorem big_of_exec (P : Prog) : ∀ n c s, exec P n c s ≠ .oof → ∃ k, Big P k c s (exec P n c s) := by
  intro n
  induction n with
  | zero => intro c s h; simp [exec] at h
  | succ n ih =>
    intro c s h
    cases c with
    | seq c d =>
      cases e : exec P n c s with
      | oof => simp [exec, e] at h
      | ok s1 =>
        have h2 : exec P n d s1 ≠ .oof := by intro e2; simp [exec, e, e2] at h
        obtain ⟨k1, b1⟩ := ih c s (by simp [e])
        obtain ⟨k2, b2⟩ := ih d s1 h2
        rw [e] at b1
        have hh : exec P (n + 1) (.seq c d) s = exec P n d s1 := by simp [exec, e]
        rw [hh]
        exact ⟨max k1 k2, .seqOk (b1.up _ (Nat.le_max_left ..)) (b2.up _ (Nat.le_max_right ..))⟩
      | _ =>
        obtain ⟨k, b⟩ := ih c s (by simp [e])
        rw [e] at b
        simp only [exec, e]
        exact ⟨k, .seqStop b (by simp)⟩
    | ite b c d =>
      cases hb : s.bs b with
      | true =>
        have hh : exec P (n + 1) (.ite b c d) s = exec P n c s := by simp [exec, hb]
        rw [hh] at h ⊢
        obtain ⟨k, B⟩ := ih c s h
        exact ⟨k, .iteT hb B⟩
      | false =>
        have hh : exec P (n + 1) (.ite b c d) s = exec P n d s := by simp [exec, hb]
        rw [hh] at h ⊢
        obtain ⟨k, B⟩ := ih d s h
        exact ⟨k, .iteF hb B⟩
    | «while» b c =>
      cases hb : s.bs b with
      | false => simp only [exec, hb]; exact ⟨0, .loopEnd hb⟩
      | true =>
        cases e : exec P n c s with
        | oof => simp [exec, hb, e] at h
        | ok s1 =>
          have hh : exec P (n + 1) (.while b c) s = exec P n (.while b c) s1 := by simp [exec, hb, e]
          rw [hh] at h ⊢
          obtain ⟨k1, b1⟩ := ih c s (by simp [e])
          obtain ⟨k2, b2⟩ := ih _ s1 h
          rw [e] at b1
          exact ⟨max k1 k2, .loopOk hb (b1.up _ (Nat.le_max_left ..)) (b2.up _ (Nat.le_max_right ..))⟩
        | _ =>
          obtain ⟨k, B⟩ := ih c s (by simp [e])
          rw [e] at B
          simp only [exec, hb, e, ite_true]
          exact ⟨k, .loopStop hb B (by simp)⟩
    | call d m f args =>
      cases hf : P[f]? with
      | none => simp only [exec, hf]; exact ⟨0, .callNone hf⟩
      | some fn =>
        have hh : exec P (n + 1) (.call d m f args) s = callOut d s (exec P n fn.body (frame s args)) := by
          simp only [exec, hf, frame]
          cases exec P n fn.body ⟨s.h, argv s.env args, fun _ => false, s.orc⟩ <;> rfl
        rw [hh] at h ⊢
        obtain ⟨k, B⟩ := ih fn.body (frame s args) (by intro e; rw [e] at h; exact h rfl)
        exact ⟨k + 1, .call hf B⟩
    | _ => exact ⟨0, .atom rfl (by simp [exec])⟩

/-- More fuel changes nothing once a run has finished. -/
theorem exec_succ (P : Prog) : ∀ n c s, exec P n c s ≠ .oof → exec P (n + 1) c s = exec P n c s := by
  intro n
  induction n with
  | zero => intro c s h; simp [exec] at h
  | succ n ih =>
    intro c s h
    cases c with
    | seq c d =>
      have hc : exec P n c s ≠ .oof := by intro e; simp [exec, e] at h
      rw [exec, exec, ih c s hc]
      cases e : exec P n c s with
      | ok s1 => exact ih d s1 (by intro e2; simp [exec, e, e2] at h)
      | _ => rfl
    | ite b c d =>
      cases hb : s.bs b with
      | true => rw [exec, exec]; simp only [hb, ite_true]; exact ih c s (by intro e; simp [exec, hb, e] at h)
      | false => rw [exec, exec]; simp only [hb]; exact ih d s (by intro e; simp [exec, hb, e] at h)
    | «while» b c =>
      cases hb : s.bs b with
      | false => simp [exec, hb]
      | true =>
        have hc : exec P n c s ≠ .oof := by intro e; simp [exec, hb, e] at h
        rw [exec, exec]; simp only [hb, ite_true]; rw [ih c s hc]
        cases e : exec P n c s with
        | ok s1 => exact ih _ s1 (by intro e2; simp [exec, hb, e, e2] at h)
        | _ => rfl
    | call d m f args =>
      cases hf : P[f]? with
      | none => simp [exec, hf]
      | some fn =>
        have hc : exec P n fn.body ⟨s.h, argv s.env args, fun _ => false, s.orc⟩ ≠ .oof := by
          intro e; simp [exec, hf, e] at h
        rw [exec, exec]; simp only [hf]; rw [ih _ _ hc]
    | _ => simp [exec]

theorem exec_le (P : Prog) {n m c s} (hm : n ≤ m) (h : exec P n c s ≠ .oof) :
    exec P m c s = exec P n c s := by
  induction hm with
  | refl => rfl
  | step _ ih => rw [exec_succ P _ c s (by rw [ih]; exact h), ih]

theorem exec_of_big {P k c s o} (h : Big P k c s o) (ho : o ≠ .oof) : ∃ n, exec P n c s = o := by
  induction h with
  | atom _ he => exact ⟨1, he.symm⟩
  | @seqOk _ c d s s1 o _ _ i1 i2 =>
    obtain ⟨n1, e1⟩ := i1 (by simp)
    obtain ⟨n2, e2⟩ := i2 ho
    refine ⟨max n1 n2 + 1, ?_⟩
    rw [exec, exec_le P (Nat.le_max_left n1 n2) (by rw [e1]; simp), e1]
    simp only
    rw [exec_le P (Nat.le_max_right n1 n2) (by rw [e2]; exact ho), e2]
  | seqStop _ hn i =>
    obtain ⟨n, e⟩ := i ho
    refine ⟨n + 1, ?_⟩
    rw [exec, e]
    split
    · exact absurd rfl (hn _)
    · rfl
  | iteT hb _ i => obtain ⟨n, e⟩ := i ho; exact ⟨n + 1, by simp [exec, hb, e]⟩
  | iteF hb _ i => obtain ⟨n, e⟩ := i ho; exact ⟨n + 1, by simp [exec, hb, e]⟩
  | loopEnd hb => exact ⟨1, by simp [exec, hb]⟩
  | loopOk hb _ _ i1 i2 =>
    obtain ⟨n1, e1⟩ := i1 (by simp)
    obtain ⟨n2, e2⟩ := i2 ho
    refine ⟨max n1 n2 + 1, ?_⟩
    rw [exec]; simp only [hb, ite_true]
    rw [exec_le P (Nat.le_max_left n1 n2) (by rw [e1]; simp), e1]
    simp only
    rw [exec_le P (Nat.le_max_right n1 n2) (by rw [e2]; exact ho), e2]
  | loopStop hb _ hn i =>
    obtain ⟨n, e⟩ := i ho
    refine ⟨n + 1, ?_⟩
    rw [exec]; simp only [hb, ite_true]; rw [e]
    split
    · exact absurd rfl (hn _)
    · rfl
  | callNone hf => exact ⟨1, by simp [exec, hf]⟩
  | @call _ d m f args s fn o hf _ i =>
    obtain ⟨n, e⟩ := i (by intro e; rw [e] at ho; exact ho rfl)
    refine ⟨n + 1, ?_⟩
    simp only [frame] at e
    rw [exec]; simp only [hf, e]
    cases o <;> rfl

/-- One command, given that calls nested less deeply agree. -/
theorem self_big {P P' : Prog} (hP : SplitProg P P') {k : Nat}
    (hC : ∀ j, j < k → ∀ c c', Split c c' → ∀ s o, Big P j c s o → Big P' j c' s o)
    {c s o j} (h : Big P j c s o) : j ≤ k → Big P' j c s o := by
  induction h with
  | @atom _ c s _ ha he =>
    intro _
    have : exec P 1 c s = exec P' 1 c s := by cases c <;> simp_all [Core.atom, exec]
    exact .atom ha (he.trans this)
  | seqOk _ _ i1 i2 => exact fun hj => .seqOk (i1 hj) (i2 hj)
  | seqStop _ hn i => exact fun hj => .seqStop (i hj) hn
  | iteT hb _ i => exact fun hj => .iteT hb (i hj)
  | iteF hb _ i => exact fun hj => .iteF hb (i hj)
  | loopEnd hb => exact fun _ => .loopEnd hb
  | loopOk hb _ _ i1 i2 => exact fun hj => .loopOk hb (i1 hj) (i2 hj)
  | loopStop hb _ hn i => exact fun hj => .loopStop hb (i hj) hn
  | @callNone _ d m f args s hf =>
    intro _
    rcases hP f with ⟨_, h2⟩ | ⟨g, g', h1, _, _⟩
    · exact .callNone h2
    · rw [hf] at h1; cases h1
  | @call j d m f args s fn o hf hb _ =>
    intro hj
    rcases hP f with ⟨h1, _⟩ | ⟨g, g', h1, h2, hs⟩
    · rw [hf] at h1; cases h1
    · rw [hf] at h1; cases h1
      exact .call h2 (hC j (by omega) _ _ hs _ _ hb)

/-- Every finished run is a run of the copied program with the same outcome. -/
theorem split_big {P P' : Prog} (hP : SplitProg P P') :
    ∀ k c c', Split c c' → ∀ s o, Big P k c s o → Big P' k c' s o := by
  intro k
  induction k using Nat.strongRecOn with
  | ind k hC =>
    have self : ∀ {c s o}, Big P k c s o → Big P' k c s o := fun h => self_big hP hC h (Nat.le_refl _)
    intro c c' hs
    induction hs with
    | refl c => exact fun s o h => self h
    | seq _ _ i1 i2 =>
      intro s o h
      cases h with
      | atom ha _ => simp [atom] at ha
      | seqOk h1 h2 => exact .seqOk (i1 _ _ h1) (i2 _ _ h2)
      | seqStop h1 hn => exact .seqStop (i1 _ _ h1) hn
    | ite _ _ i1 i2 =>
      intro s o h
      cases h with
      | atom ha _ => simp [atom] at ha
      | iteT hb h => exact .iteT hb (i1 _ _ h)
      | iteF hb h => exact .iteF hb (i2 _ _ h)
    | @loop b c c' _ i =>
      intro s o h
      generalize hw : Cmd.while b c = w at h
      induction h with
      | atom ha _ => subst hw; simp [atom] at ha
      | loopEnd hb => cases hw; exact .loopEnd hb
      | loopOk hb h1 _ _ i2 => cases hw; exact .loopOk hb (i _ _ h1) (i2 hC self i rfl)
      | loopStop hb h1 hn => cases hw; exact .loopStop hb (i _ _ h1) hn
      | _ => cases hw
    | copy _ _ i1 i2 =>
      intro s o h
      cases h with
      | atom ha _ => simp [atom] at ha
      | seqOk h1 h2 =>
        cases h1 with
        | atom ha _ => simp [atom] at ha
        | iteT hb h1 => exact .iteT hb (i1 _ _ (.seqOk h1 h2))
        | iteF hb h1 => exact .iteF hb (i2 _ _ (.seqOk h1 h2))
      | seqStop h1 hn =>
        cases h1 with
        | atom ha _ => simp [atom] at ha
        | iteT hb h1 => exact .iteT hb (i1 _ _ (.seqStop h1 hn))
        | iteF hb h1 => exact .iteF hb (i2 _ _ (.seqStop h1 hn))

/-- The checker may copy tails before it checks: what it then accepts is safe as written. -/
theorem split_sound (movedOnTrue : Bool) (P P' : Prog) (hs : SplitProg P P')
    (hP : checkProg (Rules.full movedOnTrue) P' = true)
    (f : Nat) (fn : Fn) (hf : P'[f]? = some fn) (hm : fn.params = []) (fuel : Nat) (orc : Nat → Bool) :
    run P f fuel orc ≠ .err := by
  intro e
  obtain ⟨k, B⟩ := big_of_exec P fuel _ _ (by unfold run at e; rw [e]; simp)
  unfold run at e
  rw [e] at B
  obtain ⟨n, e'⟩ := exec_of_big (split_big hs k _ _ (.refl _) _ _ B) (by simp)
  exact core_sound movedOnTrue P' hP f fn hf hm n orc e'

end SafeC.Core
