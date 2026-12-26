//===--- SemaSafeCXXCPython.cpp - CPython reference claims
//------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "SemaSafeCXXCPython.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Path.h"

using namespace clang;

namespace {

bool inCPythonHeaders(const SourceManager &SM, SourceLocation Loc,
                      StringRef Header = {}) {
  Loc = SM.getSpellingLoc(Loc);
  if (Loc.isInvalid() || !SM.isInSystemHeader(Loc))
    return false;
  if (!Header.empty() &&
      llvm::sys::path::filename(SM.getFilename(Loc)) != Header)
    return false;
  while (Loc.isValid() && SM.isInSystemHeader(Loc)) {
    if (llvm::sys::path::filename(SM.getFilename(Loc)) == "Python.h")
      return true;
    Loc = SM.getIncludeLoc(SM.getFileID(Loc));
  }
  return false;
}

bool isCPythonPointer(QualType Type, const SourceManager &SM, StringRef Tag) {
  const auto *Pointer = Type->getAs<PointerType>();
  if (!Pointer)
    return false;
  QualType Pointee = Pointer->getPointeeType();
  const auto *Record = Pointee->getAsRecordDecl();
  return !Pointee.hasQualifiers() && Record && Record->getIdentifier() &&
         Record->getName() == Tag &&
         inCPythonHeaders(SM, Record->getLocation());
}

enum class Operation { Unknown, AttachCheck, Long, Retain, Consume };

Operation operation(const CallExpr *Call, const ASTContext &Ctx) {
  const FunctionDecl *FD = Call->getDirectCallee();
  if (!FD || !FD->getIdentifier() || !FD->isExternC() || FD->isVariadic() ||
      Call->getNumArgs() != FD->getNumParams())
    return Operation::Unknown;
  const SourceManager &SM = Ctx.getSourceManager();
  // A checked redeclaration/definition cannot introduce a modeled function.
  for (const FunctionDecl *Decl : FD->redecls())
    if (!inCPythonHeaders(SM, Decl->getLocation()))
      return Operation::Unknown;

  StringRef Name = FD->getName();
  unsigned Arity = FD->getNumParams();
  QualType Result = FD->getReturnType();
  SourceLocation Loc = FD->getCanonicalDecl()->getLocation();
  if (Name == "PyThreadState_Get" && Arity == 0 &&
      inCPythonHeaders(SM, Loc, "pystate.h") &&
      isCPythonPointer(Result, SM, "_ts"))
    return Operation::AttachCheck;
  if (Name == "PyLong_FromLong" && Arity == 1 &&
      inCPythonHeaders(SM, Loc, "longobject.h") &&
      Ctx.hasSameUnqualifiedType(FD->getParamDecl(0)->getType(), Ctx.LongTy) &&
      isCPythonPointer(Result, SM, "_object"))
    return Operation::Long;
  if (Arity != 1 ||
      (!inCPythonHeaders(SM, Loc, "object.h") &&
       !inCPythonHeaders(SM, Loc, "refcount.h")) ||
      !isCPythonPointer(FD->getParamDecl(0)->getType(), SM, "_object"))
    return Operation::Unknown;
  if (Name == "Py_XNewRef" && isCPythonPointer(Result, SM, "_object"))
    return Operation::Retain;
  if (Name == "Py_DecRef" && Result->isVoidType())
    return Operation::Consume;
  return Operation::Unknown;
}

const CallExpr *directCall(const Stmt *S) {
  if (const auto *E = dyn_cast_or_null<Expr>(S))
    return dyn_cast<CallExpr>(E->IgnoreParenImpCasts());
  return nullptr;
}

const CallExpr *attachmentCheck(const Stmt *S, const ASTContext &Ctx) {
  const auto *Cast = dyn_cast<CStyleCastExpr>(S);
  if (!Cast || Cast->getCastKind() != CK_ToVoid)
    return nullptr;
  const auto *Call = directCall(Cast->getSubExpr());
  return Call && operation(Call, Ctx) == Operation::AttachCheck ? Call
                                                                : nullptr;
}

const VarDecl *directVariable(const Expr *E) {
  if (const auto *Ref = dyn_cast<DeclRefExpr>(E->IgnoreParenImpCasts()))
    return dyn_cast<VarDecl>(Ref->getDecl());
  return nullptr;
}

bool scalarInput(const Expr *E) {
  // Do not admit expressions that can call other code while a claim is
  // outstanding. The argument conversion is integral and has no callbacks.
  E = E->IgnoreParenImpCasts();
  if (isa<IntegerLiteral>(E))
    return true;
  const auto *Param = dyn_cast_or_null<ParmVarDecl>(directVariable(E));
  return Param && Param->getType().getCanonicalType()->isIntegerType() &&
         !Param->getType().isVolatileQualified();
}

} // namespace

// Verify a complete straight-line CPython reference sequence before altering
// how the existing checker sees any call. In particular, a new reference
// cannot be discarded, copied as a raw pointer, returned, or passed as an
// argument to unmapped code. The required thread-state check either returns
// with an attached state or aborts. Nothing in the recognized sequence
// detaches the state; possible CPython finalizers return to the same API call.
// Branches and RAII storage are deliberately left to a separate CFG model.
void clang::safe_cxx::cpython::collectClosedReferenceCalls(
    const FunctionDecl &Function,
    llvm::SmallPtrSetImpl<const CallExpr *> &Out) {
  if (!Function.getReturnType()->isVoidType())
    return;
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  if (!Body || Body->size() < 3)
    return;
  const ASTContext &Ctx = Function.getASTContext();
  auto First = Body->body_begin();
  const CallExpr *Check = attachmentCheck(*First, Ctx);
  if (!Check)
    return;
  ReferenceState State(Body->size(), 1);
  llvm::DenseMap<const VarDecl *, unsigned> Slots;
  llvm::SmallVector<const CallExpr *, 8> Calls{Check};
  for (++First; First != Body->body_end(); ++First) {
    const Stmt *Item = *First;
    if (const auto *Declaration = dyn_cast<DeclStmt>(Item)) {
      if (!Declaration->isSingleDecl())
        return;
      const auto *Local = dyn_cast<VarDecl>(Declaration->getSingleDecl());
      if (!Local || Local->getStorageDuration() != SD_Automatic ||
          Local->hasAttrs() || !Local->getType().isConstQualified() ||
          Local->getType().isVolatileQualified() ||
          !isCPythonPointer(Local->getType(), Ctx.getSourceManager(),
                            "_object"))
        return;
      const CallExpr *Init = directCall(Local->getInit());
      if (!Init)
        return;
      unsigned Slot = Slots.size();
      Error Effect;
      switch (operation(Init, Ctx)) {
      case Operation::Long:
        if (!scalarInput(Init->getArg(0)))
          return;
        Effect = State.acquire(Slot, /*MayBeNull=*/true);
        break;
      case Operation::Retain: {
        auto Owner = Slots.find(directVariable(Init->getArg(0)));
        if (Owner == Slots.end() ||
            State.borrow(Owner->second, /*Borrow=*/0) != Error::None)
          return;
        Effect = State.retain(/*Borrow=*/0, Slot, /*NonNullRequired=*/false);
        break;
      }
      default:
        return;
      }
      if (Effect != Error::None)
        return;
      Slots.insert({Local, Slot});
      Calls.push_back(Init);
      continue;
    }

    const CallExpr *Consume = directCall(Item);
    if (!Consume || operation(Consume, Ctx) != Operation::Consume)
      return;
    auto Owner = Slots.find(directVariable(Consume->getArg(0)));
    if (Owner == Slots.end() || State.consume(Owner->second) != Error::None)
      return;
    Calls.push_back(Consume);
  }
  if (!State.hasOutstandingClaims())
    Out.insert(Calls.begin(), Calls.end());
}
