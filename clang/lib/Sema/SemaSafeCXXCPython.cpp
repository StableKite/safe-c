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
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Path.h"
#include <optional>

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

enum class Operation {
  Unknown,
  AttachCheck,
  Long,
  Retain,
  RetainNullable,
  Consume
};

Operation operation(const FunctionDecl *FD, const ASTContext &Ctx) {
  if (!FD || !FD->getIdentifier() || !FD->isExternC() || FD->isVariadic() ||
      FD->isInvalidDecl())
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
  if (isCPythonPointer(Result, SM, "_object")) {
    if (Name == "Py_NewRef")
      return Operation::Retain;
    if (Name == "Py_XNewRef")
      return Operation::RetainNullable;
  }
  if ((Name == "Py_DecRef" || Name == "Py_XDECREF") && Result->isVoidType())
    return Operation::Consume;
  return Operation::Unknown;
}

Operation operation(const CallExpr *Call, const ASTContext &Ctx) {
  const FunctionDecl *FD = Call->getDirectCallee();
  return FD && Call->getNumArgs() == FD->getNumParams() ? operation(FD, Ctx)
                                                        : Operation::Unknown;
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

bool isNullLiteral(const Expr *E) {
  // An expression of type nullptr_t can still run arbitrary code.
  return isa<CXXNullPtrLiteralExpr>(E->IgnoreParenImpCasts());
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

const ClassTemplateSpecializationDecl *
systemStdType(QualType Type, StringRef Name, const SourceManager &SM) {
  const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
      Type->getAsCXXRecordDecl());
  if (!Spec || !Spec->getIdentifier() || Spec->getName() != Name ||
      !Spec->isInStdNamespace() ||
      Spec->getSpecializationKind() == TSK_ExplicitSpecialization ||
      !SM.isInSystemHeader(SM.getSpellingLoc(Spec->getLocation())))
    return nullptr;
  return Spec;
}

bool isReferenceOwner(QualType Type, const ASTContext &Ctx) {
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Owner = systemStdType(Type, "unique_ptr", SM);
  if (!Owner)
    return false;
  const TemplateArgumentList &Args = Owner->getTemplateArgs();
  if (Args.size() != 2 || Args[0].getKind() != TemplateArgument::Type ||
      Args[1].getKind() != TemplateArgument::Type)
    return false;
  QualType Element = Args[0].getAsType();
  if (Element.hasQualifiers() ||
      !isCPythonPointer(Ctx.getPointerType(Element), SM, "_object"))
    return false;
  const auto *Deleter =
      systemStdType(Args[1].getAsType(), "integral_constant", SM);
  if (!Deleter)
    return false;
  const TemplateArgumentList &Policy = Deleter->getTemplateArgs();
  if (Policy.size() != 2 || Policy[0].getKind() != TemplateArgument::Type ||
      Policy[1].getKind() != TemplateArgument::Declaration)
    return false;
  const auto *Release = dyn_cast<FunctionDecl>(Policy[1].getAsDecl());
  return operation(Release, Ctx) == Operation::Consume &&
         Ctx.hasSameType(Policy[0].getAsType(),
                         Ctx.getPointerType(Release->getType()));
}

bool isSystemMember(const CXXMethodDecl *Method, const ASTContext &Ctx) {
  if (!Method || Method->isInvalidDecl() ||
      Method->getTemplateSpecializationKind() == TSK_ExplicitSpecialization)
    return false;
  const SourceManager &SM = Ctx.getSourceManager();
  for (const FunctionDecl *Decl : Method->redecls())
    if (!SM.isInSystemHeader(SM.getSpellingLoc(Decl->getLocation())))
      return false;
  return true;
}

using clang::safe_cxx::cpython::Error;
using clang::safe_cxx::cpython::ReferenceState;

class ClosedSequence {
  enum class SlotKind { Manual, Scoped, Borrow };

  struct Slot {
    unsigned Index;
    SlotKind Kind;
  };

  ASTContext &Ctx;
  const unsigned Incoming;
  ReferenceState State;
  llvm::DenseMap<const VarDecl *, Slot> Slots;
  llvm::SmallVector<const Expr *, 8> Verified;

  bool acquire(unsigned Destination, const Expr *Initializer) {
    const auto *Call = directCall(Initializer);
    if (!Call)
      return false;
    if (const auto *Release = dyn_cast<CXXMemberCallExpr>(Call)) {
      auto Source = releasingOwner(Release);
      if (Source == Slots.end() ||
          State.transfer(Source->second.Index, Destination,
                         /*Replace=*/false) != Error::None)
        return false;
      Verified.push_back(Release);
      return true;
    }
    Operation Op = operation(Call, Ctx);
    switch (Op) {
    case Operation::Long:
      if (!scalarInput(Call->getArg(0)) ||
          State.acquire(Destination, /*MayBeNull=*/true) != Error::None)
        return false;
      break;
    case Operation::Retain:
    case Operation::RetainNullable: {
      auto Borrow = loanFor(Call->getArg(0));
      if (!Borrow || State.retain(*Borrow, Destination,
                                  /*NonNullRequired=*/Op == Operation::Retain) !=
                         Error::None)
        return false;
      break;
    }
    default:
      return false;
    }
    Verified.push_back(Call);
    return true;
  }

  llvm::DenseMap<const VarDecl *, Slot>::const_iterator
  releasingOwner(const CXXMemberCallExpr *Call) const {
    const CXXMethodDecl *Method = Call->getMethodDecl();
    const Expr *Receiver = Call->getImplicitObjectArgument();
    if (!isSystemMember(Method, Ctx) || !Method->getIdentifier() ||
        Method->getName() != "release" ||
        Call->getNumArgs() != 0 || !Receiver ||
        !isReferenceOwner(Receiver->getType(), Ctx))
      return Slots.end();
    auto Owner = Slots.find(directVariable(Receiver));
    return Owner != Slots.end() && Owner->second.Kind == SlotKind::Scoped
               ? Owner
               : Slots.end();
  }

  bool borrowOwner(const CXXMemberCallExpr *Get, unsigned Destination) {
    const CXXMethodDecl *Method = Get->getMethodDecl();
    const Expr *Receiver = Get->getImplicitObjectArgument();
    if (!isSystemMember(Method, Ctx) || !Method->getIdentifier() ||
        Method->getName() != "get" ||
        Get->getNumArgs() != 0 || !Receiver ||
        !isReferenceOwner(Receiver->getType(), Ctx))
      return false;
    auto Source = Slots.find(directVariable(Receiver));
    if (Source == Slots.end() || Source->second.Kind != SlotKind::Scoped ||
        State.borrow(Source->second.Index, Destination) != Error::None)
      return false;
    Verified.push_back(Get);
    return true;
  }

  std::optional<unsigned> loanFor(const Expr *Input) {
    if (const auto *Get = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Input))) {
      if (borrowOwner(Get, Incoming))
        return Incoming;
      return std::nullopt;
    }
    auto Source = Slots.find(directVariable(Input));
    if (Source == Slots.end())
      return std::nullopt;
    if (Source->second.Kind == SlotKind::Borrow)
      return Source->second.Index;
    if (Source->second.Kind == SlotKind::Manual &&
        State.borrow(Source->second.Index, Incoming) == Error::None)
      return Incoming;
    return std::nullopt;
  }

  bool nullGuard(const IfStmt *If) {
    if (If->getInit() || If->getConditionVariable() || If->getElse() ||
        If->isConstexpr() || If->isConsteval())
      return false;
    const Stmt *Then = If->getThen();
    if (const auto *Block = dyn_cast<CompoundStmt>(Then)) {
      if (Block->size() != 1)
        return false;
      Then = *Block->body_begin();
    }
    const auto *Return = dyn_cast<ReturnStmt>(Then);
    if (!Return || Return->getRetValue())
      return false;
    for (const auto &Entry : Slots)
      if (Entry.second.Kind == SlotKind::Manual &&
          State.hasOutstandingClaim(Entry.second.Index))
        return false;
    const auto *Compare =
        dyn_cast<BinaryOperator>(If->getCond()->IgnoreParenImpCasts());
    if (!Compare || Compare->getOpcode() != BO_EQ ||
        !isNullLiteral(Compare->getRHS()))
      return false;
    auto Borrow = loanFor(Compare->getLHS());
    // The true edge destroys the scoped owners; only the false (non-null)
    // edge reaches the next statement.
    return Borrow && State.assumeNonNull(*Borrow) == Error::None;
  }

  bool addLocal(const DeclStmt *Declaration) {
    if (!Declaration->isSingleDecl())
      return false;
    const auto *Local = dyn_cast<VarDecl>(Declaration->getSingleDecl());
    if (!Local || Local->getStorageDuration() != SD_Automatic ||
        Local->hasAttrs() || Local->getType().isVolatileQualified())
      return false;
    QualType Type = Local->getType();
    unsigned Index = Slots.size();
    SlotKind Kind = SlotKind::Manual;
    if (isReferenceOwner(Type, Ctx)) {
      Kind = SlotKind::Scoped;
      if (!Local->getInit())
        return false;
      const auto *Init =
          dyn_cast<CXXConstructExpr>(Local->getInit()->IgnoreImplicit());
      if (!Init || Init->getNumArgs() != 1 ||
          !isSystemMember(Init->getConstructor(), Ctx) ||
          Init->getConstructor()->isCopyOrMoveConstructor() ||
          !acquire(Index, Init->getArg(0)))
        return false;
      Verified.push_back(Init);
    } else {
      if (!Type.isConstQualified() || !Local->getInit() ||
          !isCPythonPointer(Type, Ctx.getSourceManager(), "_object"))
        return false;
      const auto *Member = dyn_cast_or_null<CXXMemberCallExpr>(
          directCall(Local->getInit()));
      if (Member && Member->getMethodDecl() &&
          Member->getMethodDecl()->getIdentifier() &&
          Member->getMethodDecl()->getName() == "get") {
        if (!borrowOwner(Member, Index))
          return false;
        Kind = SlotKind::Borrow;
      } else if (!acquire(Index, Local->getInit())) {
        return false;
      }
    }
    return Slots.try_emplace(Local, Slot{Index, Kind}).second;
  }

  bool reset(const CXXMemberCallExpr *Call) {
    const CXXMethodDecl *Method = Call->getMethodDecl();
    const Expr *Receiver = Call->getImplicitObjectArgument();
    if (!isSystemMember(Method, Ctx) || !Method->getIdentifier() ||
        Method->getName() != "reset" ||
        Call->getNumArgs() != 1 || !Receiver ||
        !isReferenceOwner(Receiver->getType(), Ctx))
      return false;
    auto Owner = Slots.find(directVariable(Receiver));
    if (Owner == Slots.end() || Owner->second.Kind != SlotKind::Scoped)
      return false;
    const Expr *Value = Call->getArg(0);
    if (isa<CXXDefaultArgExpr>(Value) || isNullLiteral(Value)) {
      if (State.clear(Owner->second.Index) != Error::None)
        return false;
    } else if (!acquire(Incoming, Value) ||
               State.transfer(Incoming, Owner->second.Index,
                              /*Replace=*/true) != Error::None) {
      return false;
    }
    Verified.push_back(Call);
    return true;
  }

  bool consume(const CallExpr *Call) {
    if (const auto *Release =
            dyn_cast_or_null<CXXMemberCallExpr>(directCall(Call->getArg(0)))) {
      auto Owner = releasingOwner(Release);
      if (Owner == Slots.end() ||
          State.consume(Owner->second.Index) != Error::None)
        return false;
      Verified.push_back(Release);
    } else {
      auto Owner = Slots.find(directVariable(Call->getArg(0)));
      if (Owner == Slots.end() || Owner->second.Kind != SlotKind::Manual ||
          State.consume(Owner->second.Index) != Error::None)
        return false;
    }
    Verified.push_back(Call);
    return true;
  }

public:
  ClosedSequence(ASTContext &Ctx, unsigned Bound)
      : Ctx(Ctx), Incoming(Bound), State(Bound + 1, Bound + 1) {}

  void verify(const CompoundStmt &Body,
              llvm::SmallPtrSetImpl<const Expr *> &Out) {
    auto First = Body.body_begin();
    const CallExpr *Check = attachmentCheck(*First, Ctx);
    if (!Check)
      return;
    Verified.push_back(Check);
    for (++First; First != Body.body_end(); ++First) {
      const Stmt *Item = *First;
      if (const auto *Declaration = dyn_cast<DeclStmt>(Item)) {
        if (!addLocal(Declaration))
          return;
        continue;
      }
      if (const auto *If = dyn_cast<IfStmt>(Item)) {
        if (!nullGuard(If))
          return;
        continue;
      }
      const CallExpr *Call = directCall(Item);
      if (const auto *Member = dyn_cast_or_null<CXXMemberCallExpr>(Call)) {
        if (!reset(Member))
          return;
      } else if (!Call || operation(Call, Ctx) != Operation::Consume ||
                 !consume(Call)) {
        return;
      }
    }
    // The local C++ owners have a fixed, stateless deleter that consumes the
    // remaining claims. A manual claim has no such scope-exit operation.
    for (const auto &Entry : Slots)
      if (Entry.second.Kind == SlotKind::Scoped &&
          State.clear(Entry.second.Index) != Error::None)
        return;
    if (!State.hasOutstandingClaims())
      Out.insert(Verified.begin(), Verified.end());
  }
};

} // namespace

// Verify a complete straight-line CPython reference sequence before altering
// how the existing checker sees any call. In particular, a new reference
// cannot be discarded, copied as a raw pointer, returned, or passed as an
// argument to unmapped code. The required thread-state check either returns
// with an attached state or aborts. Nothing in the recognized sequence
// detaches the state; possible CPython finalizers return to the same API call.
// Branches, pointer escapes and transfer out to an ABI caller require an
// interprocedural/CFG proof and are outside this model.
void clang::safe_cxx::cpython::collectClosedReferenceOperations(
    const FunctionDecl &Function, llvm::SmallPtrSetImpl<const Expr *> &Out) {
  if (!Function.getReturnType()->isVoidType())
    return;
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  if (!Body || Body->size() < 3)
    return;
  ClosedSequence(Function.getASTContext(), Body->size()).verify(*Body, Out);
}
