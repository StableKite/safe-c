//===--- SafeCBoundsFacts.h - Facts 'x - y <= c' -----------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What the Safe C bounds prover knows on one path: a closed set of difference
// constraints. Two bounded variables always have a fact between them
// ('x <= 7' and 'y >= 0' give 'x - y <= 7'), so storing every pair takes space
// quadratic in the variables, copied at every branch. Only a pair that says
// more than its two bounds is stored; the rest are worked out when asked for.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SEMA_SAFECBOUNDSFACTS_H
#define LLVM_CLANG_LIB_SEMA_SAFECBOUNDSFACTS_H

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/MathExtras.h"
#include <cstdint>
#include <optional>

namespace clang {
namespace safec {

class DiffFacts {
public:
  using VarId = unsigned;
  /// The variable that is always 0, so 'x - Zero <= c' is an upper bound.
  static constexpr VarId Zero = 0;
  // Facts beyond this magnitude are dropped, so sums of two never overflow.
  static constexpr int64_t Big = int64_t(1) << 61;
  static bool addOv(int64_t A, int64_t B, int64_t &R) {
    return llvm::AddOverflow(A, B, R) || R > Big || R < -Big;
  }

private:
  static constexpr int64_t None = INT64_MAX;
  struct Bound {
    VarId V;
    int64_t Up = None;   // V <= Up
    int64_t Down = None; // -V <= Down
    bool operator==(const Bound &O) const { return V == O.V && Up == O.Up && Down == O.Down; }
  };
  struct Pair {
    VarId X, Y;
    int64_t C; // X - Y <= C
    bool before(VarId A, VarId B) const { return X != A ? X < A : Y < B; }
  };
  // Both sorted. No Bound is without a value, no Pair names Zero.
  llvm::SmallVector<Bound, 0> Bounds;
  llvm::SmallVector<Pair, 0> Pairs;

  const Bound *findBound(VarId V) const {
    auto It = llvm::partition_point(Bounds, [V](const Bound &B) { return B.V < V; });
    return It != Bounds.end() && It->V == V ? It : nullptr;
  }
  Bound &makeBound(VarId V) {
    auto It = llvm::partition_point(Bounds, [V](const Bound &B) { return B.V < V; });
    if (It == Bounds.end() || It->V != V)
      It = Bounds.insert(It, Bound{V});
    return *It;
  }
  int64_t up(VarId V) const {
    if (V == Zero)
      return 0;
    const Bound *B = findBound(V);
    return B ? B->Up : None;
  }
  int64_t down(VarId V) const {
    if (V == Zero)
      return 0;
    const Bound *B = findBound(V);
    return B ? B->Down : None;
  }
  /// What 'x <= Up' and '-y <= Down' say of x - y.
  static int64_t implied(int64_t Up, int64_t Down) {
    int64_t R;
    return Up == None || Down == None || addOv(Up, Down, R) ? None : R;
  }
  const Pair *lowerPair(VarId X, VarId Y) const {
    return llvm::partition_point(Pairs, [=](const Pair &P) { return P.before(X, Y); });
  }
  int64_t stored(VarId X, VarId Y) const {
    const Pair *P = lowerPair(X, Y);
    return P != Pairs.end() && P->X == X && P->Y == Y ? P->C : None;
  }
  /// The least C known with X - Y <= C, or None.
  int64_t least(VarId X, VarId Y) const {
    int64_t I = implied(up(X), down(Y));
    return X == Zero || Y == Zero ? I : std::min(I, stored(X, Y));
  }
  void setPair(VarId X, VarId Y, int64_t C) {
    auto *P = const_cast<Pair *>(lowerPair(X, Y));
    if (P != Pairs.end() && P->X == X && P->Y == Y)
      P->C = std::min(P->C, C);
    else
      Pairs.insert(P, Pair{X, Y, C});
  }
  void sortPairs() {
    llvm::sort(Pairs, [](const Pair &A, const Pair &B) { return A.before(B.X, B.Y); });
    Pairs.erase(llvm::unique(Pairs, [](const Pair &A, const Pair &B) {
                  return A.X == B.X && A.Y == B.Y;
                }), Pairs.end());
  }

public:
  std::optional<int64_t> get(VarId X, VarId Y) const {
    if (X == Y)
      return 0;
    int64_t C = least(X, Y);
    return C == None ? std::nullopt : std::optional(C);
  }

  /// Adds X - Y <= C (X != Y) and closes the set again. False: no values fit.
  bool add(VarId X, VarId Y, int64_t C) {
    if (least(X, Y) <= C)
      return true;
    // Every u - X and Y - w known, except those a bound of u or w implies: what
    // they would add is implied by the bounds set below.
    using Edge = std::pair<VarId, int64_t>;
    llvm::SmallVector<Edge, 8> In{{X, 0}}, Out{{Y, 0}};
    if (X != Zero) {
      if (int64_t D = down(X); D != None)
        In.push_back({Zero, D});
      for (const Pair &P : Pairs)
        if (P.Y == X)
          In.push_back({P.X, P.C});
    }
    if (Y != Zero) {
      if (int64_t U = up(Y); U != None)
        Out.push_back({Zero, U});
      for (const Pair *P = lowerPair(Y, 0); P != Pairs.end() && P->X == Y; ++P)
        Out.push_back({P->Y, P->C});
    }
    llvm::SmallVector<Pair, 8> New;
    for (auto [U, A] : In)
      for (auto [W, B] : Out) {
        int64_t T, R;
        if (addOv(A, C, T) || addOv(T, B, R))
          continue;
        if (U == W) {
          if (R < 0)
            return false;
        } else if (W == Zero) {
          Bound &Bd = makeBound(U);
          Bd.Up = std::min(Bd.Up, R);
        } else if (U == Zero) {
          Bound &Bd = makeBound(W);
          Bd.Down = std::min(Bd.Down, R);
        } else {
          New.push_back({U, W, R});
        }
      }
    for (const Pair &P : New)
      if (P.C < least(P.X, P.Y))
        setPair(P.X, P.Y, P.C);
    return true;
  }

  /// Forgets X.
  void drop(VarId X) {
    if (const Bound *B = findBound(X))
      Bounds.erase(B);
    llvm::erase_if(Pairs, [X](const Pair &P) { return P.X == X || P.Y == X; });
  }

  /// X becomes X + K.
  void shift(VarId X, int64_t K) {
    auto Move = [](int64_t &V, int64_t By) {
      if (V != None && addOv(V, By, V))
        V = None;
    };
    if (auto *B = const_cast<Bound *>(findBound(X))) {
      Move(B->Up, K);
      Move(B->Down, -K);
      if (B->Up == None && B->Down == None)
        Bounds.erase(B);
    }
    for (Pair &P : Pairs)
      if (P.X == X)
        Move(P.C, K);
      else if (P.Y == X)
        Move(P.C, -K);
    llvm::erase_if(Pairs, [](const Pair &P) { return P.C == None; });
  }

  /// Keeps what both say: of each fact, the weaker one.
  void join(const DiffFacts &O) {
    DiffFacts J;
    // Two bounds that each differ, in opposite directions, can say less of the
    // difference after the join than both sides did before it.
    llvm::SmallVector<VarId, 8> UpHere, UpThere, DownHere, DownThere;
    auto OB = O.Bounds.begin(), OE = O.Bounds.end();
    for (const Bound &B : Bounds) {
      while (OB != OE && OB->V < B.V)
        ++OB;
      if (OB == OE)
        break;
      if (OB->V != B.V)
        continue;
      Bound N{B.V};
      if (B.Up != None && OB->Up != None) {
        N.Up = std::max(B.Up, OB->Up);
        if (B.Up != OB->Up)
          (B.Up > OB->Up ? UpHere : UpThere).push_back(B.V);
      }
      if (B.Down != None && OB->Down != None) {
        N.Down = std::max(B.Down, OB->Down);
        if (B.Down != OB->Down)
          (B.Down > OB->Down ? DownHere : DownThere).push_back(B.V);
      }
      if (N.Up != None || N.Down != None)
        J.Bounds.push_back(N);
    }
    auto Keep = [&](VarId X, VarId Y) {
      int64_t A = least(X, Y), B = O.least(X, Y);
      if (A != None && B != None && std::max(A, B) < implied(J.up(X), J.down(Y)))
        J.Pairs.push_back({X, Y, std::max(A, B)});
    };
    for (const DiffFacts *L : {static_cast<const DiffFacts *>(this), &O})
      for (const Pair &P : L->Pairs)
        Keep(P.X, P.Y);
    for (auto [Xs, Ys] : {std::pair(&UpHere, &DownThere), std::pair(&UpThere, &DownHere)})
      for (VarId X : *Xs)
        for (VarId Y : *Ys)
          if (X != Y)
            Keep(X, Y);
    J.sortPairs();
    *this = std::move(J);
  }

  /// Drops what is weaker than Old says, or not in it. These are the join of
  /// Old with something, so a pair implied by a bound that is dropped here is
  /// weaker than Old says too, and only stored pairs need a look.
  void widen(const DiffFacts &Old) {
    DiffFacts W;
    for (Bound B : Bounds) {
      if (B.Up > Old.up(B.V))
        B.Up = None;
      if (B.Down > Old.down(B.V))
        B.Down = None;
      if (B.Up != None || B.Down != None)
        W.Bounds.push_back(B);
    }
    for (const Pair &P : Pairs)
      if (int64_t C = least(P.X, P.Y);
          C <= Old.least(P.X, P.Y) && C < implied(W.up(P.X), W.down(P.Y)))
        W.Pairs.push_back({P.X, P.Y, C});
    *this = std::move(W);
  }

  /// Calls F(Y, C) for each X - Y <= C known, Zero first, until it returns true.
  template <typename Fn> bool anyFrom(VarId X, Fn F) const {
    int64_t U = up(X);
    if (X != Zero && U != None && F(Zero, U))
      return true;
    const Pair *P = lowerPair(X, 0), *E = P;
    for (; E != Pairs.end() && E->X == X; ++E)
      if (F(E->Y, std::min(E->C, implied(U, down(E->Y)))))
        return true;
    if (U == None)
      return false;
    for (const Bound &B : Bounds) {
      while (P != E && P->Y < B.V)
        ++P;
      if (B.V == X || (P != E && P->Y == B.V))
        continue;
      if (int64_t C = implied(U, B.Down); C != None && F(B.V, C))
        return true;
    }
    return false;
  }
  /// Calls F(X, C) for each X - Y <= C known, Zero first, until it returns true.
  template <typename Fn> bool anyTo(VarId Y, Fn F) const {
    int64_t D = down(Y);
    if (Y != Zero && D != None && F(Zero, D))
      return true;
    for (const Pair &P : Pairs)
      if (P.Y == Y && F(P.X, std::min(P.C, implied(up(P.X), D))))
        return true;
    if (D == None)
      return false;
    for (const Bound &B : Bounds)
      if (B.V != Y && stored(B.V, Y) == None)
        if (int64_t C = implied(B.Up, D); C != None && F(B.V, C))
          return true;
    return false;
  }

  /// Both say the same, however it is stored.
  bool operator==(const DiffFacts &O) const {
    auto Same = [&](const Pair &P) { return least(P.X, P.Y) == O.least(P.X, P.Y); };
    return Bounds == O.Bounds && llvm::all_of(Pairs, Same) && llvm::all_of(O.Pairs, Same);
  }
};

} // namespace safec
} // namespace clang

#endif
