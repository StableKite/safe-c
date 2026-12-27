//===- SafeCBoundsFactsTest.cpp - DiffFacts against a plain closed set ----===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// DiffFacts leaves out the pairs that two bounds imply. Random steps are run on
// it and on a set that stores every pair, and every answer is compared.
//
//===----------------------------------------------------------------------===//

#include "../../lib/Sema/SafeCBoundsFacts.h"
#include "gtest/gtest.h"
#include <map>
#include <random>

using clang::safec::DiffFacts;
namespace {
constexpr unsigned N = 7; // Zero and six variables
using Key = std::pair<unsigned, unsigned>;

struct Plain {
  std::map<Key, int64_t> D;
  std::optional<int64_t> get(unsigned X, unsigned Y) const {
    if (X == Y)
      return 0;
    auto It = D.find({X, Y});
    return It == D.end() ? std::nullopt : std::optional(It->second);
  }
  template <class Pred> void eraseIf(Pred P) {
    for (auto It = D.begin(); It != D.end();)
      It = P(*It) ? D.erase(It) : std::next(It);
  }
  bool add(unsigned X, unsigned Y, int64_t C) {
    if (auto Old = get(X, Y); Old && *Old <= C)
      return true;
    auto Was = D;
    for (unsigned U = 0; U != N; ++U)
      for (unsigned W = 0; W != N; ++W) {
        auto At = [&](unsigned A, unsigned B) -> std::optional<int64_t> {
          if (A == B)
            return 0;
          auto It = Was.find({A, B});
          return It == Was.end() ? std::nullopt : std::optional(It->second);
        };
        auto A = At(U, X), B = At(Y, W);
        if (!A || !B)
          continue;
        int64_t R = *A + C + *B;
        if (U == W) {
          if (R < 0)
            return false;
          continue;
        }
        auto [It, New] = D.try_emplace({U, W}, R);
        if (!New)
          It->second = std::min(It->second, R);
      }
    return true;
  }
  void drop(unsigned X) {
    eraseIf([X](auto &P) { return P.first.first == X || P.first.second == X; });
  }
  void shift(unsigned X, int64_t K) {
    for (auto &[P, C] : D)
      C += P.first == X ? K : P.second == X ? -K : 0;
  }
  void join(const Plain &O) {
    eraseIf([&](auto &P) { return !O.D.count(P.first); });
    for (auto &[P, C] : D)
      C = std::max(C, O.D.at(P));
  }
  void widen(const Plain &Old) {
    eraseIf([&](auto &P) {
      auto It = Old.D.find(P.first);
      return It == Old.D.end() || P.second > It->second;
    });
  }
  // What follows from the facts, which a widened set may no longer list.
  void close() {
    for (unsigned K = 0; K != N; ++K)
      for (unsigned U = 0; U != N; ++U)
        for (unsigned W = 0; W != N; ++W)
          if (auto A = get(U, K), B = get(K, W); U != W && A && B) {
            auto [It, New] = D.try_emplace({U, W}, *A + *B);
            It->second = std::min(It->second, *A + *B);
          }
  }
};

struct Both {
  DiffFacts F;
  Plain P, Closed; // as it was; and with everything that follows from it
  bool Widened = false;
};

void compare(const Both &B, unsigned Step) {
  for (unsigned X = 0; X != N; ++X) {
    std::map<unsigned, int64_t> From, To;
    B.F.anyFrom(X, [&](unsigned Y, int64_t C) { return !From.insert({Y, C}).second; });
    B.F.anyTo(X, [&](unsigned Y, int64_t C) { return !To.insert({Y, C}).second; });
    for (unsigned Y = 0; Y != N; ++Y) {
      auto Got = B.F.get(X, Y), Was = B.P.get(X, Y), Best = B.Closed.get(X, Y);
      if (!B.Widened) {
        ASSERT_EQ(Got, Was) << "step " << Step << ": " << X << " - " << Y;
      } else {
        // Never less than was known, and nothing that does not follow.
        if (Was)
          ASSERT_TRUE(Got && *Got <= *Was) << "step " << Step << ": lost " << X << " - " << Y;
        if (Got)
          ASSERT_TRUE(Best && *Best <= *Got) << "step " << Step << ": unsound " << X << " - " << Y;
      }
      if (X == Y)
        continue;
      auto In = [](auto &M, unsigned K) { auto It = M.find(K); return It == M.end() ? std::nullopt : std::optional(It->second); };
      ASSERT_EQ(In(From, Y), Got);
      ASSERT_EQ(In(To, Y), B.F.get(Y, X));
    }
  }
}

void run(unsigned Seed, bool Widen) {
  std::mt19937 R(Seed);
  auto Pick = [&](unsigned M) { return unsigned(R() % M); };
  Both S[3];
  for (unsigned Step = 0; Step != 400; ++Step) {
    Both &A = S[Pick(3)], &B = S[Pick(3)];
    unsigned X = Pick(N), Y = Pick(N);
    int64_t C = int64_t(Pick(41)) - 12;
    switch (Pick(Widen ? 9 : 8)) {
    case 0: case 1: case 2: case 3:
      if (X != Y) {
        bool Ok = A.F.add(X, Y, C), Was = A.P.add(X, Y, C), Best = A.Closed.add(X, Y, C);
        if (!A.Widened)
          ASSERT_EQ(Ok, Was);
        ASSERT_TRUE(Ok || !Best) << "unsound contradiction";
        ASSERT_TRUE(Was || !Ok) << "missed contradiction";
        if (!Ok || !Best)
          A = Both();
      }
      break;
    case 4:
      if (X)
        A.F.drop(X), A.P.drop(X), A.Closed.drop(X);
      break;
    case 5:
      if (X)
        A.F.shift(X, C), A.P.shift(X, C), A.Closed.shift(X, C);
      break;
    case 6:
      A = B;
      break;
    case 7:
      A.F.join(B.F), A.P.join(B.P), A.Closed.join(B.Closed);
      A.Widened |= B.Widened;
      break;
    case 8: {
      // As the prover does: the join with Old, widened by Old.
      Both Old = A;
      A.F.join(B.F), A.P.join(B.P);
      A.F.widen(Old.F), A.P.widen(Old.P);
      A.Closed.join(B.Closed);
      A.Widened = true;
      break;
    }
    }
    compare(A, Step);
    if (testing::Test::HasFatalFailure())
      return;
    ASSERT_TRUE(A.F == A.F);
    if (!A.Widened && !B.Widened)
      ASSERT_EQ(A.F == B.F, A.P.D == B.P.D);
  }
}

TEST(SafeCBoundsFactsTest, SameAsStoringEveryPair) {
  for (unsigned Seed = 0; Seed != 500 && !HasFatalFailure(); ++Seed)
    run(Seed, false);
}
TEST(SafeCBoundsFactsTest, WidenedStaysSound) {
  for (unsigned Seed = 0; Seed != 500 && !HasFatalFailure(); ++Seed)
    run(Seed, true);
}
} // namespace
