//===--- CPythonReferences.h - CPython reference claims -------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_ANALYSIS_LIFETIMESAFETY_CPYTHONREFERENCES_H
#define LLVM_CLANG_ANALYSIS_LIFETIMESAFETY_CPYTHONREFERENCES_H

#include <cassert>
#include <vector>
#include "llvm/ADT/SmallVector.h"

namespace llvm {
template <typename PtrType> class SmallPtrSetImpl;
}

namespace clang {
class CallExpr;
class CXXConstructExpr;
class CXXMethodDecl;
class CXXRecordDecl;
class Expr;
class FieldDecl;
class FunctionDecl;
class Decl;
class ASTContext;
class VarDecl;
} // namespace clang

namespace clang::safe_cxx::cpython {

// Only the specific pointer field with a checked owner declaration is storage.
const FieldDecl *referenceStorage(const CXXRecordDecl &Record);
bool declaresReferenceOwner(const CXXRecordDecl &Record);
bool isModuleReferenceStorage(const FieldDecl &Field);
bool declaresBufferExport(const CXXRecordDecl &Record);
bool hasProvenBufferExport(const CXXRecordDecl &Record);
const Expr *bufferExportInitialization(const FieldDecl &Field, const Expr &Init);
bool isBufferExportStorage(const FieldDecl &Field);
bool hasProvenScopedReferenceOperations(const CXXRecordDecl &Record);
bool isProvenEmptyOwnerInitialization(const CXXConstructExpr &Init);
bool hasProvenModuleReferenceOperations(const CXXRecordDecl &Record);
bool isProvenReferenceMember(const CXXMethodDecl &Method);
const FieldDecl *threadDetachStorage(const CXXRecordDecl &Record);
const FieldDecl *objectLockStorage(const CXXRecordDecl &Record);
const Expr *objectLockInitialization(const FieldDecl &Storage, const Expr &Init);
bool declaresOwnedReturn(const FunctionDecl &Function);
bool declaresCPythonAdapter(const FunctionDecl &Function);
void collectInvalidCPythonRegistrations(const ASTContext &Ctx,
                                       llvm::SmallVectorImpl<const Decl *> &Out);
bool hasProvenCPythonAdapter(const FunctionDecl &Function);
bool requiresCheckedCPythonAdapterCall(const FunctionDecl &Function);
bool returnsBorrowedModuleState(const FunctionDecl &Function);
bool declaresCPythonStaticRegistration(const VarDecl &Var);
bool hasProvenCPythonStaticInitializer(const VarDecl &Var);
bool declaresCPythonGCTraversal(const FunctionDecl &Function);
bool hasProvenCPythonGCTraversal(const FunctionDecl &Function);
bool hasProvenOwnedReturn(const FunctionDecl &Function);
// The result's lifetime does not depend on argument or receiver storage.
// This trait alone does not grant permission to adopt, drop or transfer it.
bool provesUTF8BufferBorrow(const FunctionDecl &Function, const CallExpr &Call);
bool provesBufferElementBorrow(const FunctionDecl &Function, const CallExpr &Call);
bool hasIndependentClaimResult(const CallExpr &Call);
bool provesIndependentClaimResult(const FunctionDecl &Function,
                                  const CallExpr &Call);

void collectClosedReferenceOperations(const FunctionDecl &Function,
                                      llvm::SmallPtrSetImpl<const Expr *> &Out);

// Each slot tracks one reference claim, not one Python object. Retaining an
// object creates an independent claim even if CPython returns the same
// address. A nullable claim can be consumed by Py_DecRef (which accepts null).
// It must be checked before being passed to Py_NewRef.
enum class Claim { Empty, NonNull, Nullable, Conditional };
enum class ObjectKind { Any, Unicode };
enum class Error {
  None, Occupied, NoClaim, SameSlot, DeadBorrow, NullBorrow, WrongObjectKind
};

class ReferenceState {
  enum class LoanKind { Unbound, Valid, Invalid };

  struct Loan {
    LoanKind Kind = LoanKind::Unbound;
    unsigned Owner = 0;
  };

  std::vector<Claim> Claims;
  std::vector<ObjectKind> Kinds;
  std::vector<Loan> Loans;

  static bool holdsClaim(Claim C) {
    return C == Claim::NonNull || C == Claim::Nullable;
  }

  void invalidate(unsigned Owner) {
    for (Loan &L : Loans)
      if (L.Kind == LoanKind::Valid && L.Owner == Owner)
        L.Kind = LoanKind::Invalid;
  }

public:
  ReferenceState(unsigned Owners, unsigned Borrows)
      : Claims(Owners, Claim::Empty), Kinds(Owners, ObjectKind::Any), Loans(Borrows) {}

  Error acquire(unsigned Owner, bool MayBeNull, ObjectKind Kind = ObjectKind::Any) {
    Claim &C = Claims.at(Owner);
    if (C != Claim::Empty)
      return Error::Occupied;
    C = MayBeNull ? Claim::Nullable : Claim::NonNull;
    Kinds.at(Owner) = Kind;
    return Error::None;
  }

  Error borrow(unsigned Owner, unsigned Borrow) {
    if (!holdsClaim(Claims.at(Owner)))
      return Error::NoClaim;
    Loans.at(Borrow) = {LoanKind::Valid, Owner};
    return Error::None;
  }

  Error useBorrow(unsigned Borrow, bool NonNullRequired,
                  ObjectKind Required = ObjectKind::Any) const {
    const Loan &L = Loans.at(Borrow);
    if (L.Kind != LoanKind::Valid || !holdsClaim(Claims.at(L.Owner)))
      return Error::DeadBorrow;
    if (NonNullRequired && Claims.at(L.Owner) != Claim::NonNull)
      return Error::NullBorrow;
    if (Required != ObjectKind::Any && Kinds.at(L.Owner) != Required)
      return Error::WrongObjectKind;
    return Error::None;
  }

  Error retain(unsigned Borrow, unsigned Destination, bool NonNullRequired) {
    if (Error E = useBorrow(Borrow, NonNullRequired); E != Error::None)
      return E;
    unsigned Source = Loans.at(Borrow).Owner;
    return acquire(Destination, Claims.at(Source) == Claim::Nullable,
                   Kinds.at(Source));
  }

  Error consume(unsigned Owner) {
    Claim &C = Claims.at(Owner);
    if (!holdsClaim(C))
      return Error::NoClaim;
    invalidate(Owner);
    C = Claim::Empty;
    Kinds.at(Owner) = ObjectKind::Any;
    return Error::None;
  }

  // An RAII owner may already be empty when reset or destroyed.
  Error clear(unsigned Owner) {
    if (Claims.at(Owner) == Claim::Empty)
      return Error::None;
    return consume(Owner);
  }

  // Replacement switches which claim is owned before the displaced claim
  // is decremented. A decref may call Python and re-enter the binding.
  Error transfer(unsigned Source, unsigned Destination, bool Replace) {
    if (Source == Destination)
      return Error::SameSlot;
    Claim &From = Claims.at(Source);
    if (!holdsClaim(From))
      return Error::NoClaim;
    Claim &To = Claims.at(Destination);
    if (To != Claim::Empty && (!Replace || !holdsClaim(To)))
      return Error::Occupied;
    invalidate(Source);
    invalidate(Destination);
    To = From;
    From = Claim::Empty;
    Kinds.at(Destination) = Kinds.at(Source);
    Kinds.at(Source) = ObjectKind::Any;
    return Error::None;
  }

  // A null check on a current borrow proves the current claim is non-null
  // on the taken edge. It cannot revive a loan invalidated by a reset.
  Error assumeNonNull(unsigned Borrow) {
    if (Error E = useBorrow(Borrow, false); E != Error::None)
      return E;
    Claims.at(Loans.at(Borrow).Owner) = Claim::NonNull;
    return Error::None;
  }

  bool hasOutstandingClaims() const {
    for (Claim C : Claims)
      if (C != Claim::Empty)
        return true;
    return false;
  }

  bool hasOutstandingClaim(unsigned Owner) const {
    return Claims.at(Owner) != Claim::Empty;
  }

  // Join paths conservatively. A conditionally acquired claim is unresolved
  // until the surrounding control-flow proof establishes which path ran.
  bool mergeFrom(const ReferenceState &Incoming) {
    assert(Claims.size() == Incoming.Claims.size() &&
           Loans.size() == Incoming.Loans.size());
    bool Changed = false;
    for (unsigned I = 0; I < Claims.size(); ++I) {
      Claim &C = Claims[I];
      Claim Other = Incoming.Claims[I];
      if (Kinds[I] != Incoming.Kinds[I] && Kinds[I] != ObjectKind::Any) {
        Kinds[I] = ObjectKind::Any;
        Changed = true;
      }
      if (C == Other)
        continue;
      Claim Joined = holdsClaim(C) && holdsClaim(Other) ? Claim::Nullable
                                                        : Claim::Conditional;
      Changed |= Joined != C;
      C = Joined;
    }
    for (unsigned I = 0; I < Loans.size(); ++I) {
      Loan &L = Loans[I];
      const Loan &Other = Incoming.Loans[I];
      if (L.Kind == LoanKind::Invalid ||
          (L.Kind == Other.Kind &&
           (L.Kind == LoanKind::Unbound || L.Owner == Other.Owner)))
        continue;
      L.Kind = LoanKind::Invalid;
      Changed = true;
    }
    return Changed;
  }
};

} // namespace clang::safe_cxx::cpython

#endif
