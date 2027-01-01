//===--- CPythonReferences.cpp - CPython reference claims ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/Analysis/Analyses/LifetimeSafety/CPythonReferences.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/Decl.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/RecordLayout.h"
#include "clang/AST/RecursiveASTVisitor.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/AST/TypeLoc.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Lex/Lexer.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/Path.h"
#include <iterator>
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
  Scalar,
  Unicode,
  Retain,
  RetainNullable,
  Consume
};

Operation operation(const FunctionDecl *FD, const ASTContext &Ctx) {
  if (!FD || !FD->getIdentifier() || FD->isVariadic() || FD->isInvalidDecl() ||
      (!FD->isExternC() && FD->getName() != "Py_XDECREF"))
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
  if (Arity == 1 && isCPythonPointer(Result, SM, "_object")) {
    QualType Input = FD->getParamDecl(0)->getType();
    if (inCPythonHeaders(SM, Loc, "longobject.h") &&
        ((Name == "PyLong_FromLong" && Ctx.hasSameType(Input, Ctx.LongTy)) ||
         (Name == "PyLong_FromUnsignedLong" && Ctx.hasSameType(Input, Ctx.UnsignedLongTy)) ||
         (Name == "PyLong_FromLongLong" && Ctx.hasSameType(Input, Ctx.LongLongTy)) ||
         (Name == "PyLong_FromUnsignedLongLong" && Ctx.hasSameType(Input, Ctx.UnsignedLongLongTy))))
      return Operation::Scalar;
    if (Name == "PyBool_FromLong" && Ctx.hasSameType(Input, Ctx.LongTy) &&
        inCPythonHeaders(SM, Loc, "boolobject.h"))
      return Operation::Scalar;
    if (Name == "PyFloat_FromDouble" && Ctx.hasSameType(Input, Ctx.DoubleTy) &&
        inCPythonHeaders(SM, Loc, "floatobject.h"))
      return Operation::Scalar;
  }
  if (Name == "PyUnicode_FromString" && Arity == 1 &&
      inCPythonHeaders(SM, Loc, "unicodeobject.h") &&
      Ctx.hasSameType(FD->getParamDecl(0)->getType(), Ctx.getPointerType(Ctx.CharTy.withConst())) &&
      isCPythonPointer(Result, SM, "_object"))
    return Operation::Unicode;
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
  if ((Name == "Py_DecRef" || Name == "Py_XDECREF") && Result->isVoidType() &&
      FD->getDeclContext()->getRedeclContext()->isTranslationUnit())
    return Operation::Consume;
  return Operation::Unknown;
}

Operation operation(const CallExpr *Call, const ASTContext &Ctx) {
  if (!Call)
    return Operation::Unknown;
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
  return E && isa<CXXNullPtrLiteralExpr>(E->IgnoreParenImpCasts());
}

bool scalarInput(const Expr *E) {
  // Do not admit expressions that can call other code while a claim is
  // outstanding. A builtin arithmetic argument has no callbacks.
  E = E->IgnoreParenImpCasts();
  if (isa<IntegerLiteral, FloatingLiteral, CXXBoolLiteralExpr>(E))
    return true;
  const auto *Param = dyn_cast_or_null<ParmVarDecl>(directVariable(E));
  return Param && Param->getType().getCanonicalType()->isArithmeticType() &&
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

bool hasMarker(const Decl &D, StringRef Key) {
  for (const auto *Attr : D.specific_attrs<AnnotateAttr>())
    if (Attr->getAnnotation() == Key && Attr->args_size() == 0)
      return true;
  return false;
}

enum class AdapterKind {
  None, CallOne, MethodNoArgs, TypeSlot, Allocate, Finalize, ModuleState,
  DeallocEntry, ErrorIndicator, NativeErrorMessage, ModuleMember, ReferenceBorrow, ReferenceRelease,
  ReferenceAdopt, DictionaryReference, SetTypeAttribute, GetAttribute, RaiseError, PublishExportNames,
  IsNone, IsExactInt, IsExactTuple, AsDouble, AsInt64, SequenceSize, SequenceItem, ReadCharacter, UnicodeType, UTF8View, UTF8CString, WriteUTF8, WriteUTF16, MakeBytes, MakeFloatByteArray, BytesView, DescriptorSlot, ConstructorError, TypeModuleReference,
  ObjectModuleReference, RegisteredBaseModule, ReplaceOwnedReference, NoneReference, WriteAddressCapsule, ReadAddressCapsule, ExactBoolean, WriteBoolean,
  IntegerType, IndexReference,
  EncodeUnicode, SequenceSnapshot, BytesReference, WriteBytes, WriteList,
  ReadNamedAttribute, WriteNamedAttribute, WriteFilesystemUTF8, TypeMROReference, SystemError,
  OwnedTupleSize, OwnedTupleItem,
  NewExceptionType, NewDictionary, CopyDictionary, DictionaryItems, WriteDictionaryEntry,
  IsTypeReference,
  RetainRegistrationObject, RetainModuleName, PublishNamedMember, WriteNumber,
  ReadNumber, CompactInteger, AcceptsBuiltin, RetainResult, WeakReferenceTarget, NewWeakReference, NativeRecordAddress
};

AdapterKind adapterKind(const FunctionDecl &Function) {
  if (hasMarker(Function, "safe_cxx.cpython.call_one"))
    return AdapterKind::CallOne;
  if (hasMarker(Function, "safe_cxx.cpython.method_no_args"))
    return AdapterKind::MethodNoArgs;
  if (hasMarker(Function, "safe_cxx.cpython.reference_borrow"))
    return AdapterKind::ReferenceBorrow;
  if (hasMarker(Function, "safe_cxx.cpython.reference_release"))
    return AdapterKind::ReferenceRelease;
  if (hasMarker(Function, "safe_cxx.cpython.reference_adopt"))
    return AdapterKind::ReferenceAdopt;
  if (hasMarker(Function, "safe_cxx.cpython.dictionary_reference"))
    return AdapterKind::DictionaryReference;
  if (hasMarker(Function, "safe_cxx.cpython.type_slot"))
    return AdapterKind::TypeSlot;
  if (hasMarker(Function, "safe_cxx.cpython.descriptor_slot"))
    return AdapterKind::DescriptorSlot;
  if (hasMarker(Function, "safe_cxx.cpython.constructor_error"))
    return AdapterKind::ConstructorError;
  if (hasMarker(Function, "safe_cxx.cpython.type_module_reference"))
    return AdapterKind::TypeModuleReference;
  if (hasMarker(Function, "safe_cxx.cpython.replace_owned_reference"))
    return AdapterKind::ReplaceOwnedReference;
  if (hasMarker(Function, "safe_cxx.cpython.registered_base_module"))
    return AdapterKind::RegisteredBaseModule;
  if (hasMarker(Function, "safe_cxx.cpython.object_module_reference"))
    return AdapterKind::ObjectModuleReference;
  if (hasMarker(Function, "safe_cxx.cpython.set_type_attribute"))
    return AdapterKind::SetTypeAttribute;
  if (hasMarker(Function, "safe_cxx.cpython.get_attribute"))
    return AdapterKind::GetAttribute;
  if (hasMarker(Function, "safe_cxx.cpython.system_error"))
    return AdapterKind::SystemError;
  if (hasMarker(Function, "safe_cxx.cpython.type_mro_reference"))
    return AdapterKind::TypeMROReference;
  if (hasMarker(Function, "safe_cxx.cpython.native_record_address"))
    return AdapterKind::NativeRecordAddress;
  if (hasMarker(Function, "safe_cxx.cpython.new_weak_reference"))
    return AdapterKind::NewWeakReference;
  if (hasMarker(Function, "safe_cxx.cpython.weak_reference_target"))
    return AdapterKind::WeakReferenceTarget;
  if (hasMarker(Function, "safe_cxx.cpython.owned_tuple_size"))
    return AdapterKind::OwnedTupleSize;
  if (hasMarker(Function, "safe_cxx.cpython.owned_tuple_item"))
    return AdapterKind::OwnedTupleItem;
  if (hasMarker(Function, "safe_cxx.cpython.new_exception_type"))
    return AdapterKind::NewExceptionType;
  if (hasMarker(Function, "safe_cxx.cpython.new_dictionary"))
    return AdapterKind::NewDictionary;
  if (hasMarker(Function, "safe_cxx.cpython.copy_dictionary"))
    return AdapterKind::CopyDictionary;
  if (hasMarker(Function, "safe_cxx.cpython.dictionary_items"))
    return AdapterKind::DictionaryItems;
  if (hasMarker(Function, "safe_cxx.cpython.write_dictionary_entry"))
    return AdapterKind::WriteDictionaryEntry;
  if (hasMarker(Function, "safe_cxx.cpython.is_type_reference"))
    return AdapterKind::IsTypeReference;
  if (hasMarker(Function, "safe_cxx.cpython.read_named_attribute"))
    return AdapterKind::ReadNamedAttribute;
  if (hasMarker(Function, "safe_cxx.cpython.write_named_attribute"))
    return AdapterKind::WriteNamedAttribute;
  if (hasMarker(Function, "safe_cxx.cpython.raise_error"))
    return AdapterKind::RaiseError;
  if (hasMarker(Function, "safe_cxx.cpython.publish_export_names"))
    return AdapterKind::PublishExportNames;
  if (hasMarker(Function, "safe_cxx.cpython.is_none"))
    return AdapterKind::IsNone;
  if (hasMarker(Function, "safe_cxx.cpython.is_exact_int"))
    return AdapterKind::IsExactInt;
  if (hasMarker(Function, "safe_cxx.cpython.is_exact_tuple"))
    return AdapterKind::IsExactTuple;
  if (hasMarker(Function, "safe_cxx.cpython.as_double"))
    return AdapterKind::AsDouble;
  if (hasMarker(Function, "safe_cxx.cpython.as_int64"))
    return AdapterKind::AsInt64;
  if (hasMarker(Function, "safe_cxx.cpython.sequence_size"))
    return AdapterKind::SequenceSize;
  if (hasMarker(Function, "safe_cxx.cpython.sequence_item"))
    return AdapterKind::SequenceItem;
  if (hasMarker(Function, "safe_cxx.cpython.sequence_snapshot"))
    return AdapterKind::SequenceSnapshot;
  if (hasMarker(Function, "safe_cxx.cpython.write_list"))
    return AdapterKind::WriteList;
  if (hasMarker(Function, "safe_cxx.cpython.read_character"))
    return AdapterKind::ReadCharacter;
  if (hasMarker(Function, "safe_cxx.cpython.none_reference"))
    return AdapterKind::NoneReference;
  if (hasMarker(Function, "safe_cxx.cpython.write_address_capsule"))
    return AdapterKind::WriteAddressCapsule;
  if (hasMarker(Function, "safe_cxx.cpython.read_address_capsule"))
    return AdapterKind::ReadAddressCapsule;
  if (hasMarker(Function, "safe_cxx.cpython.exact_boolean"))
    return AdapterKind::ExactBoolean;
  if (hasMarker(Function, "safe_cxx.cpython.write_boolean"))
    return AdapterKind::WriteBoolean;
  if (hasMarker(Function, "safe_cxx.cpython.write_number"))
    return AdapterKind::WriteNumber;
  if (hasMarker(Function, "safe_cxx.cpython.read_number"))
    return AdapterKind::ReadNumber;
  if (hasMarker(Function, "safe_cxx.cpython.compact_integer"))
    return AdapterKind::CompactInteger;
  if (hasMarker(Function, "safe_cxx.cpython.accepts_builtin"))
    return AdapterKind::AcceptsBuiltin;
  if (hasMarker(Function, "safe_cxx.cpython.retain_result"))
    return AdapterKind::RetainResult;
  if (hasMarker(Function, "safe_cxx.cpython.unicode_type"))
    return AdapterKind::UnicodeType;
  if (hasMarker(Function, "safe_cxx.cpython.integer_type"))
    return AdapterKind::IntegerType;
  if (hasMarker(Function, "safe_cxx.cpython.index_reference"))
    return AdapterKind::IndexReference;
  if (hasMarker(Function, "safe_cxx.cpython.utf8_view"))
    return AdapterKind::UTF8View;
  if (hasMarker(Function, "safe_cxx.cpython.utf8_cstring"))
    return AdapterKind::UTF8CString;
  if (hasMarker(Function, "safe_cxx.cpython.write_utf8"))
    return AdapterKind::WriteUTF8;
  if (hasMarker(Function, "safe_cxx.cpython.write_filesystem_utf8"))
    return AdapterKind::WriteFilesystemUTF8;
  if (hasMarker(Function, "safe_cxx.cpython.write_utf16"))
    return AdapterKind::WriteUTF16;
  if (hasMarker(Function, "safe_cxx.cpython.encode_unicode"))
    return AdapterKind::EncodeUnicode;
  if (hasMarker(Function, "safe_cxx.cpython.make_bytes"))
    return AdapterKind::MakeBytes;
  if (hasMarker(Function, "safe_cxx.cpython.make_float_bytearray"))
    return AdapterKind::MakeFloatByteArray;
  if (hasMarker(Function, "safe_cxx.cpython.bytes_view"))
    return AdapterKind::BytesView;
  if (hasMarker(Function, "safe_cxx.cpython.bytes_reference"))
    return AdapterKind::BytesReference;
  if (hasMarker(Function, "safe_cxx.cpython.write_bytes"))
    return AdapterKind::WriteBytes;
  if (hasMarker(Function, "safe_cxx.cpython.allocate"))
    return AdapterKind::Allocate;
  if (hasMarker(Function, "safe_cxx.cpython.free_instance"))
    return AdapterKind::Finalize;
  if (hasMarker(Function, "safe_cxx.cpython.module_state"))
    return AdapterKind::ModuleState;
  if (hasMarker(Function, "safe_cxx.cpython.dealloc_entry"))
    return AdapterKind::DeallocEntry;
  if (hasMarker(Function, "safe_cxx.cpython.error_indicator"))
    return AdapterKind::ErrorIndicator;
  if (hasMarker(Function, "safe_cxx.cpython.native_error_message"))
    return AdapterKind::NativeErrorMessage;
  if (hasMarker(Function, "safe_cxx.cpython.module_member"))
    return AdapterKind::ModuleMember;
  if (hasMarker(Function, "safe_cxx.cpython.publish_named_member"))
    return AdapterKind::PublishNamedMember;
  if (hasMarker(Function, "safe_cxx.cpython.retain_registration_object"))
    return AdapterKind::RetainRegistrationObject;
  if (hasMarker(Function, "safe_cxx.cpython.retain_module_name"))
    return AdapterKind::RetainModuleName;
  return AdapterKind::None;
}

bool fromCPython(const CallExpr &Call, const ASTContext &Ctx, StringRef Header) {
  const FunctionDecl *FD = Call.getDirectCallee();
  if (!FD || !FD->getIdentifier() || FD->isInvalidDecl() || FD->isVariadic() ||
      Call.getNumArgs() != FD->getNumParams() ||
      !FD->getDeclContext()->getRedeclContext()->isTranslationUnit())
    return false;
  const SourceManager &SM = Ctx.getSourceManager();
  for (const FunctionDecl *Decl : FD->redecls())
    if (!inCPythonHeaders(SM, Decl->getLocation(), Header))
      return false;
  return true;
}

const UnaryOperator *singleArgumentArray(const Expr *Input,
                                         const ParmVarDecl *Parameter) {
  const auto *Address = dyn_cast<UnaryOperator>(Input->IgnoreParenImpCasts());
  if (!Address || Address->getOpcode() != UO_AddrOf ||
      directVariable(Address->getSubExpr()) != Parameter || Parameter->hasAttrs() ||
      Parameter->getType().isVolatileQualified())
    return nullptr;
  return Address;
}

bool isInteger(const Expr *Input, unsigned Value) {
  const auto *Constant = dyn_cast<IntegerLiteral>(Input->IgnoreParenImpCasts());
  return Constant && Constant->getValue() == Value;
}

bool proveVectorBody(const FunctionDecl &Function, AdapterKind Kind,
                     const Expr *Returned, llvm::SmallPtrSetImpl<const Expr *> &Out) {
  ASTContext &Ctx = Function.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Call = directCall(Returned);
  if (!Call || !fromCPython(*Call, Ctx, "abstract.h") ||
      Function.getNumParams() != 2 || !isCPythonPointer(Function.getReturnType(), SM, "_object"))
    return false;
  const ParmVarDecl *First = Function.getParamDecl(0);
  const ParmVarDecl *Second = Function.getParamDecl(1);
  if (!isCPythonPointer(First->getType(), SM, "_object") ||
      !isCPythonPointer(Second->getType(), SM, "_object") ||
      !isCPythonPointer(Call->getType(), SM, "_object"))
    return false;
  StringRef Name = Call->getDirectCallee()->getName();
  bool Method = Kind == AdapterKind::MethodNoArgs;
  StringRef FixedName = Method ? "PyObject_CallMethodNoArgs" : "PyObject_CallOneArg";
  StringRef VectorName = Method ? "PyObject_VectorcallMethod" : "PyObject_Vectorcall";
  if (Name == FixedName && Call->getNumArgs() == 2 &&
      directVariable(Call->getArg(0)) == First &&
      directVariable(Call->getArg(1)) == Second) {
    Out.insert(Call);
    return true;
  }
  if (Name != VectorName || Call->getNumArgs() != 4 ||
      directVariable(Call->getArg(0)) != (Method ? Second : First) ||
      !isInteger(Call->getArg(2), 1) || !isNullLiteral(Call->getArg(3)))
    return false;
  // The address is the entire array of one initialized parameter. The call
  // has exactly one object, no offset flag and no keyword arguments, and the
  // CPython API only reads the array while the parameter is alive.
  const auto *Address = singleArgumentArray(Call->getArg(1), Method ? First : Second);
  if (!Address)
    return false;
  Out.insert(Address);
  Out.insert(Call);
  return true;
}

StringRef slotTypeName(unsigned Id) {
  switch (Id) {
    case 47: return "allocfunc";
    case 54: return "descrgetfunc";
    case 55: return "descrsetfunc";
    case 69: return "setattrofunc";
    case 74: return "freefunc";
    default: return {};
  }
}

static StringRef cpythonSlotType(const CallExpr &Call, const ASTContext &Ctx) {
  if (!fromCPython(Call, Ctx, "object.h") ||
      Call.getDirectCallee()->getName() != "PyType_GetSlot" ||
      Call.getNumArgs() != 2 || !Ctx.hasSameType(Call.getType(), Ctx.VoidPtrTy) ||
      !isCPythonPointer(Call.getArg(0)->getType(), Ctx.getSourceManager(), "_typeobject"))
    return {};
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Id = dyn_cast<IntegerLiteral>(Call.getArg(1)->IgnoreParenImpCasts());
  if (!Id || Id->getValue().getActiveBits() > 8 ||
      !(inCPythonHeaders(SM, Id->getLocation(), "typeslots.h") ||
        inCPythonHeaders(SM, Id->getLocation(), "slots_generated.h")))
    return {};
  return slotTypeName(Id->getValue().getZExtValue());
}

bool proveSlotBody(const FunctionDecl &Function, const Expr *Returned,
                   llvm::SmallPtrSetImpl<const Expr *> &Out,
                   StringRef RequiredType = {}, const Expr *ProvenDescriptorType = nullptr) {
  ASTContext &Ctx = Function.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Function.getNumParams() != 1 || !Function.getReturnType()->isFunctionPointerType() ||
      (!ProvenDescriptorType && !isCPythonPointer(Function.getParamDecl(0)->getType(), SM, "_typeobject")))
    return false;
  const auto *Cast = dyn_cast<CXXReinterpretCastExpr>(Returned->IgnoreParenImpCasts());
  if (!Cast || !Cast->getTypeInfoAsWritten() || !Ctx.hasSameType(Cast->getType(), Function.getReturnType()))
    return false;
  const auto *Call = directCall(Cast->getSubExpr());
  StringRef Expected = Call ? cpythonSlotType(*Call, Ctx) : StringRef();
  if (Expected.empty())
    return false;
  const Expr *Receiver = Call->getArg(0)->IgnoreParenImpCasts();
  if (ProvenDescriptorType ? Receiver != ProvenDescriptorType
                           : directVariable(Receiver) != Function.getParamDecl(0))
    return false;
  TypeLoc Written = Cast->getTypeInfoAsWritten()->getTypeLoc();
  auto Alias = Written.getAs<TypedefTypeLoc>();
  const auto *Decl = Alias ? Alias.getDecl() : nullptr;
  if ((!RequiredType.empty() && Expected != RequiredType) ||
      (ProvenDescriptorType && Expected != "descrgetfunc" && Expected != "descrsetfunc") ||
      !Decl || Decl->getName() != Expected || !inCPythonHeaders(SM, Decl->getLocation(), "object.h"))
    return false;
  // The stable ABI specifies the slot identity and its exact function type.
  // The resulting function pointer can still be null. This proves neither a
  // call through it nor a fallback to any other slot type.
  Out.insert(Cast);
  Out.insert(Call);
  return true;
}

enum class OwnerMethod { Invalid, Adopt, Drop, Get, Reset, Release, Copy, Move, Assign, Deleted };

bool declaresCopyableOwner(const CXXRecordDecl &Record) {
  return hasMarker(Record, "safe_cxx.cpython.copyable_reference");
}

OwnerMethod ownerMethod(const CXXMethodDecl &Method, QualType Pointer) {
  if (Method.isImplicit() || Method.isVirtual() || Method.isStatic() ||
      Method.isVariadic() || Method.getTrailingRequiresClause() ||
      Method.getTemplatedKind() != FunctionDecl::TK_NonTemplate)
    return OwnerMethod::Invalid;
  const auto *Ctor = dyn_cast<CXXConstructorDecl>(&Method);
  if (Method.isDeleted()) {
    if ((Ctor && Ctor->isCopyOrMoveConstructor()) ||
        Method.isCopyAssignmentOperator() || Method.isMoveAssignmentOperator())
      return OwnerMethod::Deleted;
    return OwnerMethod::Invalid;
  }
  if (Method.getAccess() != AS_public || Method.isDefaulted() ||
      Method.getRefQualifier() != RQ_None || Method.isVolatile())
    return OwnerMethod::Invalid;
  ASTContext &Ctx = Method.getASTContext();
  if (Ctor && Ctor->isMoveConstructor() && Method.getNumParams() == 1 &&
      (declaresCopyableOwner(*Method.getParent()) || hasMarker(*Method.getParent(), "safe_cxx.cpython.reference")) &&
      Ctx.hasSameType(Method.getParamDecl(0)->getType(),
                      Ctx.getRValueReferenceType(Ctx.getCanonicalTagType(Method.getParent()))))
    return OwnerMethod::Move;
  if (declaresCopyableOwner(*Method.getParent()) && Method.getNumParams() == 1) {
    QualType RecordType = Ctx.getCanonicalTagType(Method.getParent());
    QualType Input = Method.getParamDecl(0)->getType();
    if (Ctor && Ctor->isCopyConstructor() &&
        Ctx.hasSameType(Input, Ctx.getLValueReferenceType(RecordType.withConst())))
      return OwnerMethod::Copy;
    if (Method.isCopyAssignmentOperator() && !Method.isConst() &&
        Ctx.hasSameType(Input, RecordType) &&
        Ctx.hasSameType(Method.getReturnType(), Ctx.getLValueReferenceType(RecordType)))
      return OwnerMethod::Assign;
  }
  bool AcceptsPointer = Method.getNumParams() == 1 &&
      Ctx.hasSameType(Method.getParamDecl(0)->getType(), Pointer);
  if (Ctor)
    return AcceptsPointer && Ctor->isExplicit() ? OwnerMethod::Adopt
                                                : OwnerMethod::Invalid;
  if (isa<CXXDestructorDecl>(Method))
    return OwnerMethod::Drop;
  if (!Method.getIdentifier())
    return OwnerMethod::Invalid;
  StringRef Name = Method.getName();
  if (Name == "reset" && AcceptsPointer && Method.getReturnType()->isVoidType() &&
      !Method.isConst() && (!Method.getParamDecl(0)->hasDefaultArg() ||
                            isNullLiteral(Method.getParamDecl(0)->getDefaultArg())))
    return OwnerMethod::Reset;
  if (Method.getNumParams() != 0 || !Ctx.hasSameType(Method.getReturnType(), Pointer))
    return OwnerMethod::Invalid;
  if (Name == "get" && Method.isConst())
    return OwnerMethod::Get;
  if (Name == "release" && !Method.isConst())
    return OwnerMethod::Release;
  return OwnerMethod::Invalid;
}

const FieldDecl *ownerField(const CXXRecordDecl &Record,
                           bool VerifyInitializer = true) {
  const CXXRecordDecl *Definition = Record.getDefinition();
  if (!Definition || (!hasMarker(*Definition, "safe_cxx.cpython.reference") &&
                      !declaresCopyableOwner(*Definition)) ||
      !Definition->hasAttr<FinalAttr>() || Definition->isUnion() ||
      Definition->getNumBases() || Definition->isDependentType() ||
      Definition->friend_begin() != Definition->friend_end())
    return nullptr;
  auto Field = Definition->field_begin();
  const auto *Storage = Field == Definition->field_end() ? nullptr : *Field;
  if (!Storage || ++Field != Definition->field_end() ||
      Storage->getAccess() != AS_private || Storage->isMutable() ||
      Storage->getType().hasQualifiers() ||
      !isCPythonPointer(Storage->getType(), Record.getASTContext().getSourceManager(),
                        "_object") || !Storage->hasInClassInitializer() ||
      (VerifyInitializer && !isNullLiteral(Storage->getInClassInitializer())))
    return nullptr;
  bool Seen[static_cast<unsigned>(OwnerMethod::Deleted)] = {};
  for (const Decl *D : Definition->decls()) {
    if (D == Storage || D->isImplicit() || isa<AccessSpecDecl>(D))
      continue;
    const auto *Method = dyn_cast<CXXMethodDecl>(D);
    if (!Method)
      return nullptr;
    auto Kind = ownerMethod(*Method, Storage->getType());
    if (Kind == OwnerMethod::Invalid)
      return nullptr;
    if (Kind == OwnerMethod::Deleted)
      continue;
    unsigned Index = static_cast<unsigned>(Kind);
    if (Seen[Index])
      return nullptr;
    Seen[Index] = true;
  }
  const auto Last = declaresCopyableOwner(*Definition) ? OwnerMethod::Deleted : OwnerMethod::Copy;
  for (unsigned Index = static_cast<unsigned>(OwnerMethod::Adopt);
       Index < static_cast<unsigned>(Last); ++Index)
    if (!Seen[Index] && !(Last == OwnerMethod::Deleted &&
                         Index == static_cast<unsigned>(OwnerMethod::Reset)))
      return nullptr;
  if (Definition->hasSimpleCopyConstructor() || Definition->hasSimpleMoveConstructor() ||
      Definition->hasSimpleCopyAssignment() || Definition->hasSimpleMoveAssignment())
    return nullptr;
  return Storage;
}

bool namesStorage(const Expr *Value, const FieldDecl &Storage) {
  if (!Value)
    return false;
  const auto *Member = dyn_cast<MemberExpr>(Value->IgnoreParenImpCasts());
  return Member && Member->getMemberDecl() == &Storage &&
         isa<CXXThisExpr>(Member->getBase()->IgnoreParenImpCasts());
}

const FieldDecl *scopedResourceField(const CXXRecordDecl &Record, StringRef Marker) {
  const auto *Definition = Record.getDefinition();
  if (!Definition || !hasMarker(*Definition, Marker) ||
      !Definition->hasAttr<FinalAttr>() || Definition->isUnion() || Definition->getNumBases() ||
      !isa<FunctionDecl>(Definition->getDeclContext()) ||
      Definition->friend_begin() != Definition->friend_end())
    return nullptr;
  auto Field = Definition->field_begin();
  const auto *Storage = Field == Definition->field_end() ? nullptr : *Field;
  if (!Storage || ++Field != Definition->field_end() || Storage->getAccess() != AS_private ||
      Storage->isMutable() || Storage->getType().isVolatileQualified() || !Storage->hasInClassInitializer())
    return nullptr;
  return Storage;
}

const FieldDecl *threadDetachField(const CXXRecordDecl &Record) {
  const auto *Storage = scopedResourceField(Record, "safe_cxx.cpython.thread_detach_scope");
  return Storage && Storage->getType().isConstQualified() &&
                 isCPythonPointer(Storage->getType(), Record.getASTContext().getSourceManager(), "_ts") ? Storage : nullptr;
}

bool threadAttachToken(QualType Type, const ASTContext &Ctx) {
  const auto Tokens = Ctx.getTranslationUnitDecl()->lookup(
      DeclarationName(&Ctx.Idents.get("PyGILState_STATE")));
  for (const NamedDecl *Candidate : Tokens)
    if (const auto *Alias = dyn_cast<TypedefNameDecl>(Candidate);
        Alias && inCPythonHeaders(Ctx.getSourceManager(), Alias->getLocation(), "pystate.h") &&
        Ctx.hasSameUnqualifiedType(Type, Alias->getUnderlyingType()))
      return true;
  return false;
}

const FieldDecl *threadAttachField(const CXXRecordDecl &Record) {
  const auto *Storage = scopedResourceField(Record, "safe_cxx.cpython.thread_attach_scope");
  if (!Storage || !Storage->getType().isConstQualified())
    return nullptr;
  const auto &Ctx = Record.getASTContext();
  const auto *Init = dyn_cast<DeclRefExpr>(Storage->getInClassInitializer()->IgnoreParenImpCasts());
  const auto *Unlocked = Init ? dyn_cast<EnumConstantDecl>(Init->getDecl()) : nullptr;
  return Unlocked && Unlocked->getName() == "PyGILState_UNLOCKED" &&
                 inCPythonHeaders(Ctx.getSourceManager(), Unlocked->getLocation(), "pystate.h") &&
                 threadAttachToken(Storage->getType(), Ctx) &&
                 Ctx.hasSameUnqualifiedType(Unlocked->getType(), Storage->getType()) ? Storage : nullptr;
}

const FieldDecl *objectLockField(const CXXRecordDecl &Record) {
  const auto *Storage = scopedResourceField(Record, "safe_cxx.cpython.object_lock_scope");
  const auto *Type = Storage ? Storage->getType()->getAsRecordDecl() : nullptr;
  const ASTContext &Ctx = Record.getASTContext();
  return Type && Type->getIdentifier() && (Type->getName() == "PyCriticalSection" ||
                                           Type->getName() == "PyCriticalSection2") &&
                 !Storage->getType().hasQualifiers() && Storage->getType().isTriviallyCopyableType(Ctx) &&
                 inCPythonHeaders(Ctx.getSourceManager(), Type->getLocation(), "critical_section.h") ? Storage : nullptr;
}

const CallExpr *saveThreadState(const CXXConstructorDecl &Ctor, const FieldDecl &Storage,
                                bool Attach = false) {
  const ASTContext &Ctx = Ctor.getASTContext();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Ctor.getBody());
  if (Ctor.getNumParams() != 0 || Ctor.getNumCtorInitializers() != 1 ||
      !Body || !Body->body_empty())
    return nullptr;
  const auto *Init = *Ctor.init_begin();
  const auto *Save = Init->getMember() == &Storage ? directCall(Init->getInit()) : nullptr;
  return Save && fromCPython(*Save, Ctx, Attach ? "pystate.h" : "ceval.h") &&
                 Save->getNumArgs() == 0 && Save->getDirectCallee()->getName() ==
                     (Attach ? "PyGILState_Ensure" : "PyEval_SaveThread") &&
                 (Attach ? threadAttachToken(Save->getType(), Ctx) :
                  isCPythonPointer(Save->getType(), Ctx.getSourceManager(), "_ts")) ? Save : nullptr;
}

const CallExpr *restoreThreadState(const CXXDestructorDecl &Dtor, const FieldDecl &Storage,
                                   bool Attach = false) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Dtor.getBody());
  const auto *Restore = Body && Body->size() == 1 ? directCall(Body->body_front()) : nullptr;
  return Restore && fromCPython(*Restore, Dtor.getASTContext(), Attach ? "pystate.h" : "ceval.h") &&
                 Restore->getNumArgs() == 1 && Restore->getDirectCallee()->getName() ==
                     (Attach ? "PyGILState_Release" : "PyEval_RestoreThread") &&
                 Restore->getType()->isVoidType() && namesStorage(Restore->getArg(0), Storage) ? Restore : nullptr;
}

struct ThreadDetachOperations {
  const CXXConstructorDecl *Constructor;
  const CallExpr *Save;
  const CallExpr *Restore;
};

struct ScopedResourceMembers {
  const CXXConstructorDecl *Constructor = nullptr;
  const CXXDestructorDecl *Destructor = nullptr;
};

std::optional<ScopedResourceMembers> scopedResourceMembers(const CXXRecordDecl &Definition,
                                                           const FieldDecl &Storage) {
  ScopedResourceMembers Members;
  for (const Decl *D : Definition.decls()) {
    if (D == &Storage || D->isImplicit() || isa<AccessSpecDecl>(D))
      continue;
    const auto *Method = dyn_cast<CXXMethodDecl>(D);
    if (!Method)
      return std::nullopt;
    if (Method->isDeleted())
      continue;
    if (const auto *C = dyn_cast<CXXConstructorDecl>(Method); C && !Members.Constructor)
      Members.Constructor = C;
    else if (const auto *D = dyn_cast<CXXDestructorDecl>(Method); D && !Members.Destructor)
      Members.Destructor = D;
    else
      return std::nullopt;
  }
  if (!Members.Constructor || !Members.Destructor ||
      Definition.hasSimpleCopyConstructor() || Definition.hasSimpleMoveConstructor() ||
      Definition.hasSimpleCopyAssignment() || Definition.hasSimpleMoveAssignment())
    return std::nullopt;
  return Members;
}

std::optional<ThreadDetachOperations> verifyThreadScopeMembers(const CXXRecordDecl &Record,
                                                                bool Attach) {
  const auto *Storage = Attach ? threadAttachField(Record) : threadDetachField(Record);
  if (!Storage || (!Attach && !isNullLiteral(Storage->getInClassInitializer())))
    return std::nullopt;
  const auto Members = scopedResourceMembers(*Record.getDefinition(), *Storage);
  if (!Members)
    return std::nullopt;
  const auto *Save = saveThreadState(*Members->Constructor, *Storage, Attach);
  const auto *Restore = restoreThreadState(*Members->Destructor, *Storage, Attach);
  if (!Save || !Restore)
    return std::nullopt;
  return ThreadDetachOperations{Members->Constructor, Save, Restore};
}

const VarDecl *returnedCallable(const Stmt *Item) {
  const auto *Return = dyn_cast<ReturnStmt>(Item);
  const auto *Expression = Return ? Return->getRetValue() : nullptr;
  const auto *Call = Expression ? directCall(Expression->IgnoreImplicit()) : nullptr;
  const auto *Operator = dyn_cast_or_null<CXXOperatorCallExpr>(Call);
  if (Operator)
    return Operator->getOperator() == OO_Call && Operator->getNumArgs() == 1
               ? directVariable(Operator->getArg(0)) : nullptr;
  return Call && Call->getNumArgs() == 0 ? directVariable(Call->getCallee()) : nullptr;
}

bool returnsThreadInvocation(const FunctionDecl &Fn, const Stmt *Item, bool Attach) {
  if (!hasMarker(Fn, Attach ? "safe_cxx.cpython.public_attached_call" :
                              "safe_cxx.cpython.public_detached_call"))
    return !Attach && Fn.getNumParams() == 1 && returnedCallable(Item) == Fn.getParamDecl(0);
  if (!Fn.getNumParams() || !Fn.getParamDecl(0)->hasAttr<NoEscapeAttr>())
    return false;
  const auto *Return = dyn_cast<ReturnStmt>(Item);
  const auto *Value = Return ? Return->getRetValue() : nullptr;
  const auto *Call = Value ? directCall(Value->IgnoreImplicit()) : nullptr;
  if (!Call)
    return false;
  const auto *Operator = dyn_cast<CXXOperatorCallExpr>(Call);
  if (Operator && (Operator->getOperator() != OO_Call || !Operator->getNumArgs()))
    return false;
  const unsigned Offset = Operator ? 1 : 0;
  const Expr *Callable = Operator ? Operator->getArg(0) : Call->getCallee();
  if (directVariable(Callable) != Fn.getParamDecl(0) || Call->getNumArgs() != Fn.getNumParams() - 1 + Offset)
    return false;
  for (unsigned I = 1; I < Fn.getNumParams(); ++I) {
    const auto *Parameter = Fn.getParamDecl(I);
    const Expr *Argument = Call->getArg(I - 1 + Offset)->IgnoreParenImpCasts();
    QualType ParameterType = Parameter->getType();
    if (Parameter->isParameterPack()) {
      const auto *Pack = dyn_cast<PackExpansionExpr>(Argument);
      const auto *Expansion = ParameterType->getAs<PackExpansionType>();
      if (!Pack || !Expansion || !Fn.isDependentContext())
        return false;
      Argument = Pack->getPattern();
      ParameterType = Expansion->getPattern();
    }
    if (!ParameterType->isLValueReferenceType() || directVariable(Argument) != Parameter)
      return false;
  }
  return true;
}

std::optional<ThreadDetachOperations> scopedThreadOperation(const CXXRecordDecl &Record,
                                                             bool Attach) {
  const auto Operations = verifyThreadScopeMembers(Record, Attach);
  const auto *Function = dyn_cast<FunctionDecl>(Record.getDeclContext());
  const auto *Body = Function ? dyn_cast_or_null<CompoundStmt>(Function->getBody()) : nullptr;
  if (!Operations || !Body || Body->size() != 3)
    return std::nullopt;
  auto Items = Body->body_begin();
  const auto *LocalClass = dyn_cast<DeclStmt>(Items[0]);
  const auto *Local = dyn_cast<DeclStmt>(Items[1]);
  const auto *Guard = Local && Local->isSingleDecl() ? dyn_cast<VarDecl>(Local->getSingleDecl()) : nullptr;
  const auto *Init = Guard && Guard->getInit()
                         ? dyn_cast<CXXConstructExpr>(Guard->getInit()->IgnoreImplicit()) : nullptr;
  if (!LocalClass || !LocalClass->isSingleDecl() || LocalClass->getSingleDecl() != &Record ||
      !Guard || !Guard->hasLocalStorage() || Guard->getType()->getAsCXXRecordDecl() != &Record)
    return std::nullopt;
  const bool DeferredDefaultInit = Function->isDependentContext() && !Guard->getInit();
  if (!DeferredDefaultInit && (!Init || Init->getNumArgs() != 0 ||
      Init->getConstructor()->getCanonicalDecl() != Operations->Constructor->getCanonicalDecl()))
    return std::nullopt;

  return returnsThreadInvocation(*Function, Items[2], Attach) ? Operations : std::nullopt;
}

bool namesParameterStorage(const Expr *Value, const FieldDecl &Storage,
                           const ParmVarDecl *Parameter) {
  const auto *Member = Value ? dyn_cast<MemberExpr>(Value->IgnoreParenImpCasts()) : nullptr;
  return Member && Member->getMemberDecl() == &Storage &&
         directVariable(Member->getBase()) == Parameter;
}

const Expr *assignedParameterStorage(const Stmt *Item, const FieldDecl &Storage,
                                     const ParmVarDecl *Parameter) {
  const auto *Assign = dyn_cast<BinaryOperator>(Item);
  return Assign && Assign->getOpcode() == BO_Assign &&
                 namesParameterStorage(Assign->getLHS(), Storage, Parameter)
             ? Assign->getRHS() : nullptr;
}

const Expr *assignedStorage(const Stmt *Item, const FieldDecl &Storage) {
  const auto *Assign = dyn_cast<BinaryOperator>(Item);
  if (!Assign || Assign->getOpcode() != BO_Assign ||
      !namesStorage(Assign->getLHS(), Storage))
    return nullptr;
  return Assign->getRHS();
}

const Expr *returnedValue(const Stmt *Item) {
  const auto *Return = dyn_cast<ReturnStmt>(Item);
  return Return ? Return->getRetValue() : nullptr;
}

const VarDecl *saveStorage(const Stmt *Item, const FieldDecl &Storage) {
  const auto *Declaration = dyn_cast<DeclStmt>(Item);
  const auto *Local = Declaration && Declaration->isSingleDecl()
                          ? dyn_cast<VarDecl>(Declaration->getSingleDecl())
                          : nullptr;
  if (!Local || Local->getStorageDuration() != SD_Automatic || Local->hasAttrs() ||
      !Local->getASTContext().hasSameUnqualifiedType(Local->getType(), Storage.getType()) ||
      Local->getType().isVolatileQualified() || !namesStorage(Local->getInit(), Storage))
    return nullptr;
  return Local;
}

bool proveOwnerMethod(const CXXMethodDecl &Method, const FieldDecl &Storage,
                      llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Method.getBody());
  if (!Body)
    return false;
  OwnerMethod Kind = ownerMethod(Method, Storage.getType());
  auto Items = Body->body_begin();
  if (Kind == OwnerMethod::Copy) {
    // Both the empty path and the checked retain must leave one valid claim
    // in the destination. The source remains an owner on either path.
    if (Body->size() != 3 || !Storage.hasInClassInitializer() ||
        !isNullLiteral(Storage.getInClassInitializer()))
      return false;
    const auto &Ctor = cast<CXXConstructorDecl>(Method);
    if (Ctor.getNumCtorInitializers() != 1 || (*Ctor.init_begin())->isWritten())
      return false;
    const auto *Source = Method.getParamDecl(0);
    const auto *Guard = dyn_cast<IfStmt>(Items[0]);
    const auto *Compare = Guard ? dyn_cast_or_null<BinaryOperator>(Guard->getCond()) : nullptr;
    const auto *Return = Guard ? dyn_cast<ReturnStmt>(Guard->getThen()) : nullptr;
    const auto *Attached = attachmentCheck(Items[1], Method.getASTContext());
    const auto *Retain = directCall(assignedStorage(Items[2], Storage));
    if (!Guard || Guard->getInit() || Guard->getConditionVariable() || Guard->getElse() ||
        Guard->isConstexpr() || Guard->isConsteval() ||
        !Compare || Compare->getOpcode() != BO_EQ || !isNullLiteral(Compare->getRHS()) ||
        !namesParameterStorage(Compare->getLHS(), Storage, Source) || !Return ||
        Return->getRetValue() || !Attached || !Retain ||
        operation(Retain, Method.getASTContext()) != Operation::Retain ||
        !namesParameterStorage(Retain->getArg(0), Storage, Source))
      return false;
    Operations.insert(Attached);
    Operations.insert(Retain);
    return true;
  }
  if (Kind == OwnerMethod::Move) {
    const auto &Ctor = cast<CXXConstructorDecl>(Method);
    if (Body->size() != 1 || Ctor.getNumCtorInitializers() != 1)
      return false;
    const auto *Init = *Ctor.init_begin();
    const auto *Source = Method.getParamDecl(0);
    return Init->getMember() == &Storage &&
           namesParameterStorage(Init->getInit(), Storage, Source) &&
           isNullLiteral(assignedParameterStorage(Items[0], Storage, Source));
  }
  if (Kind == OwnerMethod::Assign) {
    // The source is already a separate owner, including in self-assignment.
    // Move the displaced claim to the parameter for ordinary destruction.
    if (Body->size() != 4)
      return false;
    const auto *Source = Method.getParamDecl(0);
    const auto *Previous = saveStorage(Items[0], Storage);
    const auto *Replacement = assignedStorage(Items[1], Storage);
    const auto *Displaced = assignedParameterStorage(Items[2], Storage, Source);
    const auto *Result = returnedValue(Items[3]);
    const auto *Self = Result ? dyn_cast<UnaryOperator>(Result->IgnoreParenImpCasts()) : nullptr;
    return Previous && Displaced && directVariable(Displaced) == Previous &&
           namesParameterStorage(Replacement, Storage, Source) && Self &&
           Self->getOpcode() == UO_Deref &&
           isa<CXXThisExpr>(Self->getSubExpr()->IgnoreParenImpCasts());
  }
  if (Kind == OwnerMethod::Adopt) {
    const auto &Ctor = cast<CXXConstructorDecl>(Method);
    if (!Body->body_empty() || Ctor.getNumCtorInitializers() != 1)
      return false;
    const CXXCtorInitializer *Init = *Ctor.init_begin();
    const ParmVarDecl *Input = Ctor.getParamDecl(0);
    return (!Input->hasDefaultArg() || isNullLiteral(Input->getDefaultArg())) &&
           Init->getMember() == &Storage && directVariable(Init->getInit()) == Input;
  }
  if (Kind == OwnerMethod::Get)
    return Body->size() == 1 && namesStorage(returnedValue(Items[0]), Storage);
  if (Kind == OwnerMethod::Drop) {
    if (Body->size() != 1)
      return false;
    const auto *Call = directCall(Items[0]);
    if (!Call || operation(Call, Method.getASTContext()) != Operation::Consume ||
        !namesStorage(Call->getArg(0), Storage))
      return false;
    Operations.insert(Call);
    return true;
  }
  if ((Kind != OwnerMethod::Release && Kind != OwnerMethod::Reset) || Body->size() != 3)
    return false;
  const VarDecl *Previous = saveStorage(Items[0], Storage);
  const Expr *Value = assignedStorage(Items[1], Storage);
  if (!Previous || !Value)
    return false;
  if (Kind == OwnerMethod::Release) {
    const Expr *Result = returnedValue(Items[2]);
    return Result && isNullLiteral(Value) && directVariable(Result) == Previous;
  }
  const auto *Call = directCall(Items[2]);
  if (directVariable(Value) != Method.getParamDecl(0) || !Call ||
      operation(Call, Method.getASTContext()) != Operation::Consume ||
      directVariable(Call->getArg(0)) != Previous)
    return false;
  Operations.insert(Call);
  return true;
}

const FieldDecl *moduleReferenceField(const CXXRecordDecl &Record) {
  const CXXRecordDecl *Definition = Record.getDefinition();
  if (!Definition || !hasMarker(*Definition, "safe_cxx.cpython.module_reference") ||
      !Definition->hasAttr<FinalAttr>() || Definition->isUnion() ||
      Definition->getNumBases() || Definition->isDependentType() ||
      Definition->friend_begin() != Definition->friend_end() ||
      Definition->hasSimpleCopyConstructor() || Definition->hasSimpleMoveConstructor() ||
      Definition->hasSimpleCopyAssignment() || Definition->hasSimpleMoveAssignment())
    return nullptr;
  auto Field = Definition->field_begin();
  const auto *Storage = Field == Definition->field_end() ? nullptr : *Field;
  if (!Storage || ++Field != Definition->field_end() ||
      Storage->getAccess() != AS_private || Storage->isMutable() ||
      Storage->getType().hasQualifiers() || Storage->hasInClassInitializer() ||
      !isCPythonPointer(Storage->getType(), Record.getASTContext().getSourceManager(), "_object"))
    return nullptr;
  bool HasGetter = false;
  bool HasReset = false;
  bool HasZeroInitializer = false;
  for (const Decl *D : Definition->decls()) {
    if (D == Storage || D->isImplicit() || isa<AccessSpecDecl>(D))
      continue;
    const auto *Method = dyn_cast<CXXMethodDecl>(D);
    if (!Method)
      return nullptr;
    if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(Method);
        Ctor && Ctor->isDefaulted() && Ctor->getNumParams() == 0) {
      if (HasZeroInitializer)
        return nullptr;
      HasZeroInitializer = true;
      continue;
    }
    auto Kind = ownerMethod(*Method, Storage->getType());
    if (Kind == OwnerMethod::Deleted)
      continue;
    if (Kind == OwnerMethod::Get && !HasGetter)
      HasGetter = true;
    else if (Kind == OwnerMethod::Reset && !HasReset)
      HasReset = true;
    else
      return nullptr;
  }
  return HasZeroInitializer && HasGetter && HasReset ? Storage : nullptr;
}

bool isProvenOwner(const CXXRecordDecl &Record) {
  const FieldDecl *Storage = ownerField(Record);
  if (!Storage)
    return false;
  for (const CXXMethodDecl *Method : Record.getDefinition()->methods()) {
    if (Method->isImplicit() || Method->isDeleted())
      continue;
    llvm::SmallPtrSet<const Expr *, 4> Operations;
    if (!proveOwnerMethod(*Method, *Storage, Operations))
      return false;
  }
  return true;
}

bool nullClaimThrows(const Stmt *Item, const VarDecl *Source) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Compare = Guard ? dyn_cast_or_null<BinaryOperator>(Guard->getCond()) : nullptr;
  const auto *FailureExpr = Guard ? dyn_cast<Expr>(Guard->getThen()) : nullptr;
  const auto *Failure = FailureExpr ? dyn_cast<CXXThrowExpr>(FailureExpr->IgnoreImplicit()) : nullptr;
  return Guard && !Guard->getInit() && !Guard->getConditionVariable() && !Guard->getElse() &&
         !Guard->isConstexpr() && !Guard->isConsteval() && Compare && Compare->getOpcode() == BO_EQ &&
         isNullLiteral(Compare->getRHS()) && directVariable(Compare->getLHS()) == Source &&
         Failure && Failure->getSubExpr();
}

const CXXConstructExpr *returnedClaimConstruction(const Stmt *Item) {
  const auto *Result = returnedValue(Item);
  const auto *Cast = Result ? dyn_cast<CXXFunctionalCastExpr>(Result->IgnoreImplicit()) : nullptr;
  return Cast && Cast->getCastKind() == CK_ConstructorConversion
             ? dyn_cast<CXXConstructExpr>(Cast->getSubExpr()->IgnoreImplicit()) : nullptr;
}

bool proveReferenceBorrow(const FunctionDecl &Fn, const CompoundStmt &Body,
                          llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 3 || Fn.getNumParams() != 1)
    return false;
  const auto *Source = Fn.getParamDecl(0);
  auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[1], Ctx);
  const auto *Init = returnedClaimConstruction(Items[2]);
  if (!isCPythonPointer(Source->getType(), Ctx.getSourceManager(), "_object") ||
      !nullClaimThrows(Items[0], Source) || !Attached || !Init || Init->getNumArgs() != 1 ||
      !Ctx.hasSameType(Init->getType(), Fn.getReturnType()) ||
      ownerMethod(*Init->getConstructor(), Source->getType()) != OwnerMethod::Adopt)
    return false;
  const auto *Retain = directCall(Init->getArg(0));
  if (!Retain || operation(Retain, Ctx) != Operation::Retain ||
      directVariable(Retain->getArg(0)) != Source)
    return false;

  Operations.insert(Attached);
  Operations.insert(Retain);
  Operations.insert(Init);
  return true;
}

bool proveDictionaryReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                              llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 4 ||
      (Fn.getNumParams() != 2 && Fn.getNumParams() != 3))
    return false;
  auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Declaration = dyn_cast<DeclStmt>(Items[1]);
  const auto *Output = Declaration && Declaration->isSingleDecl()
                           ? dyn_cast<VarDecl>(Declaration->getSingleDecl()) : nullptr;
  const auto *Call = directCall(Items[2]);
  const auto *Callee = Call ? Call->getDirectCallee() : nullptr;
  const auto *Result = returnedClaimConstruction(Items[3]);
  if (!Attached || !Output || !Output->hasLocalStorage() ||
      !isCPythonPointer(Output->getType(), SM, "_object") ||
      !isNullLiteral(Output->getInit()) || !Callee || !Callee->getIdentifier() ||
      !Callee->isExternC() || Callee->isInvalidDecl() || Callee->isVariadic() ||
      !Ctx.hasSameType(Callee->getReturnType(), Ctx.IntTy) ||
      !inCPythonHeaders(SM, Callee->getCanonicalDecl()->getLocation(), "dictobject.h") ||
      !Result || Result->getNumArgs() != 1 || directVariable(Result->getArg(0)) != Output ||
      !Ctx.hasSameType(Result->getType(), Fn.getReturnType()) ||
      ownerMethod(*Result->getConstructor(), Output->getType()) != OwnerMethod::Adopt)
    return false;

  unsigned Count = Fn.getNumParams();
  if (Callee->getName() != (Count == 2 ? "PyDict_GetItemRef" : "PyDict_SetDefaultRef") ||
      Callee->getNumParams() != Count + 1 || Call->getNumArgs() != Count + 1)
    return false;
  for (const FunctionDecl *Decl : Callee->redecls())
    if (!inCPythonHeaders(SM, Decl->getLocation()))
      return false;
  for (unsigned I = 0; I < Count; ++I) {
    const auto *Parameter = Fn.getParamDecl(I);
    QualType Input = Callee->getParamDecl(I)->getType();
    if (!isCPythonPointer(Input, SM, "_object") ||
        !Ctx.hasSameType(Parameter->getType(), Input) ||
        directVariable(Call->getArg(I)) != Parameter)
      return false;
  }
  const auto *Address = dyn_cast<UnaryOperator>(Call->getArg(Count)->IgnoreParenImpCasts());
  if (!Address || Address->getOpcode() != UO_AddrOf ||
      directVariable(Address->getSubExpr()) != Output ||
      !Ctx.hasSameType(Callee->getParamDecl(Count)->getType(),
                       Ctx.getPointerType(Output->getType())))
    return false;

  // Both APIs write either a new reference or null. Returning the local
  // result through the owner constructor consumes exactly that reference.
  Operations.insert(Attached);
  Operations.insert(Address);
  Operations.insert(Call);
  Operations.insert(Result);
  return true;
}

const Expr *forwardedMoveSource(const Expr *Input, const CXXRecordDecl &Owner) {
  const auto *Move = dyn_cast<CXXConstructExpr>(Input->IgnoreImplicit());
  const auto *MoveArg = Move && Move->getNumArgs() == 1
                           ? dyn_cast<CXXStaticCastExpr>(Move->getArg(0)->IgnoreParenImpCasts()) : nullptr;
  if (!Move || !Move->getConstructor()->isMoveConstructor() ||
      Move->getConstructor()->getParent()->getCanonicalDecl() != Owner.getCanonicalDecl() ||
      !MoveArg || MoveArg->getCastKind() != CK_NoOp || !MoveArg->isXValue() ||
      !MoveArg->getTypeInfoAsWritten()->getType()->isRValueReferenceType())
    return nullptr;
  return MoveArg->getSubExpr();
}

bool movesClaimIntoField(const CXXConstructorDecl &Ctor) {
  const auto *Definition = Ctor.getParent()->getDefinition();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Ctor.getBody());
  if (!Definition || Definition->isUnion() || Definition->getNumBases() ||
      !Body || !Body->body_empty() || Ctor.getNumCtorInitializers() != 1 ||
      Ctor.getNumParams() != 1 || Ctor.getParamDecl(0)->getType()->isLValueReferenceType())
    return false;
  const auto *Destructor = Definition->getDestructor();
  if (!Destructor || (!Destructor->isImplicit() && !Destructor->isDefaulted()))
    return false;
  const auto It = Definition->field_begin();
  const auto *Init = *Ctor.init_begin();
  const auto *Field = Init->getMember();
  if (!Field || It == Definition->field_end() || *It != Field ||
      std::next(It) != Definition->field_end() || Field->isMutable() ||
      Field->getAccess() != AS_private || Field->getType().hasQualifiers() ||
      !Ctor.getASTContext().hasSameType(Field->getType(), Ctor.getParamDecl(0)->getType().getNonReferenceType()))
    return false;
  const auto *Owner = Field->getType()->getAsCXXRecordDecl();
  const auto *Source = Owner && isProvenOwner(*Owner) ? forwardedMoveSource(Init->getInit(), *Owner) : nullptr;
  return Source && directVariable(Source) == Ctor.getParamDecl(0);
}

bool provesCarrierAssignment(const CXXMethodDecl &Method) {
  if (!Method.isCopyAssignmentOperator() || Method.getNumParams() != 1 || Method.isVirtual() ||
      Method.isConst() || Method.isVolatile() || Method.isVariadic())
    return false;
  const auto &Ctx = Method.getASTContext();
  const auto Object = Method.getThisType()->getPointeeType();
  const auto *Parameter = Method.getParamDecl(0);
  if (!Ctx.hasSameType(Parameter->getType(), Object) ||
      !Ctx.hasSameType(Method.getReturnType(), Ctx.getLValueReferenceType(Object)))
    return false;
  const auto *Definition = Method.getParent()->getDefinition();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Method.getBody());
  if (!Definition || Definition->isUnion() || Definition->getNumBases() || !Body || Body->size() != 2)
    return false;
  auto Items = Body->body_begin();
  const auto *Assignment = dyn_cast<Expr>(Items[0]);
  const auto *Call = Assignment ? dyn_cast<CXXOperatorCallExpr>(Assignment->IgnoreImplicit()) : nullptr;
  const auto *Target = Call ? dyn_cast_or_null<CXXMethodDecl>(Call->getDirectCallee()) : nullptr;
  if (!Target || Call->getOperator() != OO_Equal || Call->getNumArgs() != 2)
    return false;
  const auto *Destination = dyn_cast<MemberExpr>(Call->getArg(0)->IgnoreParenImpCasts());
  const auto *Field = Destination ? dyn_cast<FieldDecl>(Destination->getMemberDecl()) : nullptr;
  const auto It = Definition->field_begin();
  if (!Field || It == Definition->field_end() || *It != Field || std::next(It) != Definition->field_end() ||
      !namesStorage(Destination, *Field))
    return false;
  const auto *Owner = Field->getType()->getAsCXXRecordDecl();
  const auto *OwnedPointer = Owner && isProvenOwner(*Owner) ? ownerField(*Owner) : nullptr;
  if (!OwnedPointer || Target->getParent()->getCanonicalDecl() != Owner->getCanonicalDecl() ||
      ownerMethod(*Target, OwnedPointer->getType()) != OwnerMethod::Assign ||
      !namesParameterStorage(forwardedMoveSource(Call->getArg(1), *Owner), *Field, Parameter))
    return false;
  const auto *Result = returnedValue(Items[1]);
  const auto *Self = Result ? dyn_cast<UnaryOperator>(Result->IgnoreParenImpCasts()) : nullptr;
  return Self && Self->getOpcode() == UO_Deref &&
         isa<CXXThisExpr>(Self->getSubExpr()->IgnoreParenImpCasts());
}

bool proveReferenceAdopt(const FunctionDecl &Fn,
                         llvm::SmallPtrSetImpl<const Expr *> &Operations,
                         unsigned Depth = 0) {
  const auto &Ctx = Fn.getASTContext();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Fn.getBody());
  if (Depth == 8 || !Owner || !Body || Body->body_empty() || Fn.getNumParams() != 1 ||
      Fn.isCXXInstanceMember() || Fn.isVariadic() || Fn.isExternC())
    return false;
  const auto *Source = Fn.getParamDecl(0);
  const auto *Init = returnedClaimConstruction(Body->body_back());
  if (!isCPythonPointer(Source->getType(), Ctx.getSourceManager(), "_object") ||
      !Init || Init->getNumArgs() != 1 || !Ctx.hasSameType(Init->getType(), Fn.getReturnType()))
    return false;
  if (isProvenOwner(*Owner)) {
    if (Body->size() != 2 || !nullClaimThrows(Body->body_front(), Source) ||
        ownerMethod(*Init->getConstructor(), Source->getType()) != OwnerMethod::Adopt ||
        directVariable(Init->getArg(0)) != Source)
      return false;
    Operations.insert(Init);
    return true;
  }
  const auto *Argument = Init->getArg(0)->IgnoreImplicit();
  if (const auto *Temporary = dyn_cast<MaterializeTemporaryExpr>(Argument))
    Argument = Temporary->getSubExpr()->IgnoreImplicit();
  const auto *Transfer = directCall(Argument);
  const auto *Callee = Transfer ? Transfer->getDirectCallee() : nullptr;
  llvm::SmallPtrSet<const Expr *, 4> Contents;
  if (Body->size() != 1 || !movesClaimIntoField(*Init->getConstructor()) ||
      !Callee || Transfer->getNumArgs() != 1 || directVariable(Transfer->getArg(0)) != Source ||
      adapterKind(*Callee) != AdapterKind::ReferenceAdopt ||
      !proveReferenceAdopt(*Callee, Contents, Depth + 1))
    return false;
  Operations.insert(Transfer);
  return true;
}

void proveReturningAdoption(const FunctionDecl &Fn,
                           llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Fn.getBody());
  if (!Body || Body->size() != 2)
    return;
  auto Items = Body->body_begin();
  const auto &Ctx = Fn.getASTContext();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Result = returnedValue(Items[1]);
  const auto *Adopt = Result ? directCall(Result->IgnoreImplicit()) : nullptr;
  const auto *Callee = Adopt ? Adopt->getDirectCallee() : nullptr;
  llvm::SmallPtrSet<const Expr *, 4> Contents;
  if (!Attached || !Callee || Adopt->getNumArgs() != 1 ||
      !Ctx.hasSameType(Adopt->getType(), Fn.getReturnType()) ||
      adapterKind(*Callee) != AdapterKind::ReferenceAdopt || !proveReferenceAdopt(*Callee, Contents))
    return;
  const auto *Acquire = directCall(Adopt->getArg(0));
  if (!Acquire || operation(Acquire, Ctx) != Operation::Scalar || !scalarInput(Acquire->getArg(0)))
    return;
  Operations.insert(Attached);
  Operations.insert(Acquire);
  Operations.insert(Adopt);
}

bool proveReferenceRelease(const FunctionDecl &Fn,
                           llvm::SmallPtrSetImpl<const Expr *> &Operations,
                           unsigned Depth = 0) {
  const auto *Forwarder = dyn_cast<CXXMethodDecl>(&Fn);
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Fn.getBody());
  if (Depth == 8 || !Forwarder || !Fn.isCXXInstanceMember() || Forwarder->isVirtual() ||
      Forwarder->isConst() || Forwarder->isVolatile() || Fn.isVariadic() ||
      Fn.getNumParams() != 0 || !Body ||
      Body->size() != 1 ||
      !isCPythonPointer(Fn.getReturnType(), Fn.getASTContext().getSourceManager(), "_object"))
    return false;
  const auto *Result = returnedValue(Body->body_front());
  const auto *Call = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Result));
  const auto *Target = Call ? Call->getMethodDecl() : nullptr;
  const auto *Receiver = Call ? Call->getImplicitObjectArgument() : nullptr;
  const auto *Field = Receiver ? dyn_cast<MemberExpr>(Receiver->IgnoreParenImpCasts()) : nullptr;
  const auto *Storage = Field ? dyn_cast<FieldDecl>(Field->getMemberDecl()) : nullptr;
  if (!Storage || !isa<CXXThisExpr>(Field->getBase()->IgnoreParenImpCasts()) ||
      Storage->getParent() != Forwarder->getParent() || Storage->getType()->isReferenceType() ||
      !Target || !Target->getIdentifier() || Target->getName() != "release" ||
      Call->getNumArgs() != 0)
    return false;
  const auto *Record = Storage->getType()->getAsCXXRecordDecl();
  if (!Record || Record->getCanonicalDecl() != Target->getParent()->getCanonicalDecl())
    return false;
  if (isProvenOwner(*Record)) {
    const auto *Owner = ownerField(*Record);
    if (!Owner || ownerMethod(*Target, Owner->getType()) != OwnerMethod::Release)
      return false;
  } else {
    llvm::SmallPtrSet<const Expr *, 4> Forwarded;
    if (adapterKind(*Target) != AdapterKind::ReferenceRelease ||
        !proveReferenceRelease(*Target, Forwarded, Depth + 1))
      return false;
  }
  Operations.insert(Call);
  return true;
}

class OwnerPresenceChecks : public RecursiveASTVisitor<OwnerPresenceChecks> {
  llvm::SmallPtrSetImpl<const Expr *> &Operations;

  void check(const Expr *Input) {
    const auto *Call = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Input));
    const auto *Method = Call ? Call->getMethodDecl() : nullptr;
    if (!Method || !Method->getIdentifier() || Method->getName() != "get")
      return;
    const CXXRecordDecl &Owner = *Method->getParent();
    if (isProvenOwner(Owner) ||
        clang::safe_cxx::cpython::hasProvenModuleReferenceOperations(Owner))
      Operations.insert(Call);
  }

public:
  explicit OwnerPresenceChecks(llvm::SmallPtrSetImpl<const Expr *> &Operations)
      : Operations(Operations) {}

  bool VisitImplicitCastExpr(ImplicitCastExpr *Cast) {
    if (Cast->getCastKind() == CK_PointerToBoolean)
      check(Cast->getSubExpr());
    return true;
  }

  bool VisitBinaryOperator(BinaryOperator *Compare) {
    if (!Compare->isEqualityOp())
      return true;
    if (isNullLiteral(Compare->getLHS()))
      check(Compare->getRHS());
    if (isNullLiteral(Compare->getRHS()))
      check(Compare->getLHS());
    return true;
  }
};

bool isReferenceOwner(QualType Type, const ASTContext &Ctx) {
  if (const auto *Record = Type->getAsCXXRecordDecl(); Record && isProvenOwner(*Record))
    return true;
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

bool isReferenceMethod(const CXXMethodDecl *Method, const ASTContext &Ctx) {
  return isSystemMember(Method, Ctx) || (Method && isProvenOwner(*Method->getParent()));
}

using clang::safe_cxx::cpython::Error;
using clang::safe_cxx::cpython::ObjectKind;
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
  const bool ReturnsOwned;
  const ReturnStmt **OwnedReturn;
  const ReturnStmt *LastTransfer = nullptr;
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
    case Operation::Unicode: {
      const auto *Name = dyn_cast<StringLiteral>(Call->getArg(0)->IgnoreParenImpCasts());
      if (!Name || !Name->isOrdinary() ||
          State.acquire(Destination, /*MayBeNull=*/true, ObjectKind::Unicode) != Error::None)
        return false;
      break;
    }
    case Operation::Scalar:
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
    default: {
      const FunctionDecl *FD = Call->getDirectCallee();
      if (!FD || Call->getNumArgs() != 2)
        return false;
      AdapterKind Kind = adapterKind(*FD);
      if ((Kind != AdapterKind::CallOne && Kind != AdapterKind::MethodNoArgs) ||
          !clang::safe_cxx::cpython::hasProvenCPythonAdapter(*FD))
        return false;
      auto First = loanFor(Call->getArg(0));
      if (!First || State.useBorrow(*First, true) != Error::None)
        return false;
      auto Second = loanFor(Call->getArg(1));
      if (!Second || State.useBorrow(*Second, true,
                                     Kind == AdapterKind::MethodNoArgs ? ObjectKind::Unicode
                                                                       : ObjectKind::Any) != Error::None ||
          State.acquire(Destination, /*MayBeNull=*/true) != Error::None)
        return false;
      break;
    }
    }
    Verified.push_back(Call);
    return true;
  }

  llvm::DenseMap<const VarDecl *, Slot>::const_iterator
  releasingOwner(const CXXMemberCallExpr *Call) const {
    const CXXMethodDecl *Method = Call->getMethodDecl();
    const Expr *Receiver = Call->getImplicitObjectArgument();
    if (!isReferenceMethod(Method, Ctx) || !Method->getIdentifier() ||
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
    if (!isReferenceMethod(Method, Ctx) || !Method->getIdentifier() ||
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
    if (!Return)
      return false;
    const Expr *Result = Return->getRetValue();
    if (ReturnsOwned ? (!Result || !isNullLiteral(Result)) : Result != nullptr)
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
          !isReferenceMethod(Init->getConstructor(), Ctx) ||
          Init->getConstructor()->isCopyOrMoveConstructor())
        return false;
      const Expr *Value = Init->getArg(0);
      if (const auto *Default = dyn_cast<CXXDefaultArgExpr>(Value))
        Value = Default->getExpr();
      if (!isNullLiteral(Value) && !acquire(Index, Value))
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
    if (!isReferenceMethod(Method, Ctx) || !Method->getIdentifier() ||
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
  ClosedSequence(ASTContext &Ctx, unsigned Bound, bool ReturnsOwned,
                 const ReturnStmt **OwnedReturn)
      : Ctx(Ctx), Incoming(Bound), State(Bound + 1, Bound + 1),
        ReturnsOwned(ReturnsOwned), OwnedReturn(OwnedReturn) {}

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
      if (const auto *Return = dyn_cast<ReturnStmt>(Item)) {
        if (!ReturnsOwned || First + 1 != Body.body_end())
          return;
        const Expr *Result = Return->getRetValue();
        if (!Result || (!isNullLiteral(Result) &&
                        (!acquire(Incoming, Result) ||
                         State.consume(Incoming) != Error::None)))
          return;
        LastTransfer = Return;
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
    if (State.hasOutstandingClaims() || (ReturnsOwned && !LastTransfer))
      return;
    Out.insert(Verified.begin(), Verified.end());
    if (OwnedReturn)
      *OwnedReturn = LastTransfer;
  }
};

} // namespace

namespace clang::safe_cxx::cpython {

bool declaresReferenceOwner(const CXXRecordDecl &Record) {
  const CXXRecordDecl *Definition = Record.getDefinition();
  const CXXRecordDecl &D = Definition ? *Definition : Record;
  return hasMarker(D, "safe_cxx.cpython.reference") ||
         declaresCopyableOwner(D) ||
         hasMarker(D, "safe_cxx.cpython.module_reference");
}

bool isModuleReferenceStorage(const FieldDecl &Field) {
  const auto *Parent = dyn_cast<CXXRecordDecl>(Field.getParent());
  return Parent && moduleReferenceField(*Parent) == &Field;
}

bool hasProvenScopedReferenceOperations(const CXXRecordDecl &Record) {
  return isProvenOwner(Record);
}

bool isProvenEmptyOwnerInitialization(const CXXConstructExpr &Init) {
  const auto *Ctor = Init.getConstructor();
  if (!Ctor || Ctor->isCopyOrMoveConstructor() || Init.getNumArgs() != 1)
    return false;
  const Expr *Input = Init.getArg(0);
  if (const auto *Default = dyn_cast<CXXDefaultArgExpr>(Input))
    Input = Default->getExpr();
  // The checked adopter stores null directly. No existing claim is
  // consumed and there is no C API call during this construction.
  return isNullLiteral(Input) && isProvenOwner(*Ctor->getParent());
}

const FieldDecl *referenceStorage(const CXXRecordDecl &Record) {
  // The field's definition is visited before delayed initializers are parsed.
  // Method and call proofs still require the actual null initializer.
  if (const FieldDecl *Slot = ownerField(Record, /*VerifyInitializer=*/false))
    return Slot;
  return moduleReferenceField(Record);
}

const FieldDecl *threadDetachStorage(const CXXRecordDecl &Record) {
  return threadDetachField(Record);
}

const FieldDecl *objectLockStorage(const CXXRecordDecl &Record) {
  return objectLockField(Record);
}

const Expr *objectLockInitialization(const FieldDecl &Storage, const Expr &Init) {
  const auto *Record = dyn_cast<CXXRecordDecl>(Storage.getParent());
  if (!Record || objectLockField(*Record) != &Storage)
    return nullptr;
  const auto *List = dyn_cast<InitListExpr>(Init.IgnoreImplicit());
  const auto *Written = List && List->isSemanticForm() && List->getSyntacticForm()
                            ? List->getSyntacticForm() : List;
  if (!Written || Written->getNumInits())
    return nullptr;
  return List->isSemanticForm() ? List : List->getSemanticForm();
}

bool hasProvenModuleReferenceOperations(const CXXRecordDecl &Record) {
  const FieldDecl *Storage = moduleReferenceField(Record);
  if (!Storage)
    return false;
  for (const CXXMethodDecl *Method : Record.getDefinition()->methods()) {
    if (Method->isImplicit() || Method->isDeleted() ||
        (isa<CXXConstructorDecl>(Method) && Method->isDefaulted()))
      continue;
    llvm::SmallPtrSet<const Expr *, 4> Operations;
    if (!proveOwnerMethod(*Method, *Storage, Operations))
      return false;
  }
  return true;
}

bool isProvenReferenceMember(const CXXMethodDecl &Method) {
  if (hasMarker(Method, "safe_cxx.cpython.reference_assignment"))
    return provesCarrierAssignment(Method);
  const CXXRecordDecl &Record = *Method.getParent();
  const FieldDecl *Storage = ownerField(Record);
  if (!Storage)
    Storage = moduleReferenceField(Record);
  llvm::SmallPtrSet<const Expr *, 4> Operations;
  return Storage && proveOwnerMethod(Method, *Storage, Operations);
}

bool declaresOwnedReturn(const FunctionDecl &Function) {
  return hasMarker(Function, "safe_cxx.cpython.owned_return");
}

bool declaresCPythonAdapter(const FunctionDecl &Function) {
  return adapterKind(Function) != AdapterKind::None;
}

static const Expr *simpleGuardCondition(const IfStmt *Guard) {
  if (!Guard || Guard->getInit() || Guard->getConditionVariable() || Guard->getElse() ||
      Guard->isConstexpr() || Guard->isConsteval())
    return nullptr;
  return Guard->getCond()->IgnoreParenImpCasts();
}

static const Expr *negatedOperand(const Expr *Condition) {
  const auto *Test = dyn_cast_or_null<UnaryOperator>(Condition);
  return Test && Test->getOpcode() == UO_LNot ? Test->getSubExpr() : nullptr;
}

static bool proveSystemErrorReturn(const Stmt *Branch, bool PointerResult,
                                   const ASTContext &Ctx,
                                   llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Failure = dyn_cast<CompoundStmt>(Branch);
  if (!Failure || Failure->size() != 2)
    return false;
  const Expr *Result = returnedValue(Failure->body_back());
  if (PointerResult) {
    if (!isNullLiteral(Result))
      return false;
  } else {
    const auto *Negative = Result ? dyn_cast<UnaryOperator>(Result->IgnoreParenImpCasts()) : nullptr;
    if (!Negative || Negative->getOpcode() != UO_Minus || !isInteger(Negative->getSubExpr(), 1))
      return false;
  }
  const CallExpr *Error = directCall(*Failure->body_begin());
  if (!Error || !fromCPython(*Error, Ctx, "pyerrors.h") ||
      Error->getDirectCallee()->getName() != "PyErr_SetString" || Error->getNumArgs() != 2)
    return false;
  const auto *Message = dyn_cast<StringLiteral>(Error->getArg(1)->IgnoreParenImpCasts());
  const Expr *Type = Error->getArg(0)->IgnoreParenImpCasts();
  const auto *Exception = directVariable(Type);
  if (!Message || !Message->isOrdinary() || !Exception || !Exception->hasGlobalStorage() ||
      Exception->getName() != "PyExc_SystemError" ||
      !isCPythonPointer(Exception->getType(), Ctx.getSourceManager(), "_object"))
    return false;
  for (const VarDecl *Decl : Exception->redecls())
    if (!inCPythonHeaders(Ctx.getSourceManager(), Decl->getLocation(), "pyerrors.h"))
      return false;
  Operations.insert(Type);
  Operations.insert(Error);
  return true;
}

static bool proveMissingAllocator(const IfStmt *Guard, const VarDecl *Slot,
                                  const ASTContext &Ctx,
                                  llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const Expr *Test = negatedOperand(simpleGuardCondition(Guard));
  return Test && directVariable(Test) == Slot &&
         proveSystemErrorReturn(Guard->getThen(), true, Ctx, Operations);
}

static bool proveTypeAttributeSetter(const FunctionDecl &Function, const CompoundStmt &Body,
                                     llvm::SmallPtrSetImpl<const Expr *> &Out) {
  const ASTContext &Ctx = Function.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Body.size() != 5 || Function.getNumParams() != 3 ||
      !Ctx.hasSameType(Function.getReturnType(), Ctx.IntTy))
    return false;
  for (const ParmVarDecl *Parameter : Function.parameters())
    if (!isCPythonPointer(Parameter->getType(), SM, "_object"))
      return false;

  auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Invalid = dyn_cast<IfStmt>(Items[1]);
  const auto *Outer = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Invalid));
  const auto *Inner = Outer ? dyn_cast<BinaryOperator>(Outer->getLHS()->IgnoreParenImpCasts()) : nullptr;
  const Expr *NoReceiver = Inner ? negatedOperand(Inner->getLHS()->IgnoreParenImpCasts()) : nullptr;
  const Expr *NoKey = Outer ? negatedOperand(Outer->getRHS()->IgnoreParenImpCasts()) : nullptr;
  if (!Attached || !Outer || Outer->getOpcode() != BO_LOr || !Inner || Inner->getOpcode() != BO_LOr ||
      !NoReceiver || directVariable(NoReceiver) != Function.getParamDecl(0) ||
      !NoKey || directVariable(NoKey) != Function.getParamDecl(1))
    return false;
  const auto *Check = directCall(negatedOperand(Inner->getRHS()->IgnoreParenImpCasts()));
  if (!Check || !fromCPython(*Check, Ctx, "object.h") ||
      Check->getDirectCallee()->getName() != "PyType_Check" || Check->getNumArgs() != 1 ||
      directVariable(Check->getArg(0)) != Function.getParamDecl(0) ||
      !Ctx.hasSameType(Check->getType(), Ctx.IntTy))
    return false;

  const auto *Declaration = dyn_cast<DeclStmt>(Items[2]);
  const auto *Slot = Declaration && Declaration->isSingleDecl()
                         ? dyn_cast<VarDecl>(Declaration->getSingleDecl()) : nullptr;
  if (!Slot || Slot->hasAttrs() || !Slot->getType().isConstQualified() ||
      Slot->getType().isVolatileQualified() || Slot->getStorageDuration() != SD_Automatic)
    return false;
  const auto *Lookup = directCall(Slot->getInit());
  const auto *Getter = Lookup ? Lookup->getDirectCallee() : nullptr;
  if (!Getter || Lookup->getNumArgs() != 1 || adapterKind(*Getter) != AdapterKind::TypeSlot)
    return false;
  const auto *Address = dyn_cast<UnaryOperator>(Lookup->getArg(0)->IgnoreParenImpCasts());
  const auto *Builtin = Address && Address->getOpcode() == UO_AddrOf
                            ? directVariable(Address->getSubExpr()) : nullptr;
  if (!Builtin || !Builtin->hasExternalStorage() || !Builtin->getIdentifier() ||
      Builtin->getName() != "PyType_Type" || !isCPythonPointer(Address->getType(), SM, "_typeobject"))
    return false;
  for (const VarDecl *Decl : Builtin->redecls())
    if (!inCPythonHeaders(SM, Decl->getLocation(), "object.h"))
      return false;
  const auto *GetterBody = dyn_cast_or_null<CompoundStmt>(Getter->getBody());
  const auto *GetterResult = GetterBody && GetterBody->size() == 1
                                  ? returnedValue(GetterBody->body_front()) : nullptr;
  llvm::SmallPtrSet<const Expr *, 8> Verified;
  if (!GetterResult || !proveSlotBody(*Getter, GetterResult, Verified, "setattrofunc"))
    return false;
  Verified.clear();
  const auto *Missing = dyn_cast<IfStmt>(Items[3]);
  const Expr *MissingTest = negatedOperand(simpleGuardCondition(Missing));
  if (!MissingTest || directVariable(MissingTest) != Slot ||
      !proveSystemErrorReturn(Invalid->getThen(), false, Ctx, Verified) ||
      !proveSystemErrorReturn(Missing->getThen(), false, Ctx, Verified))
    return false;
  const auto *Set = directCall(returnedValue(Items[4]));
  if (!Set || Set->getDirectCallee() || Set->getNumArgs() != 3 || directVariable(Set->getCallee()) != Slot)
    return false;
  for (unsigned I = 0; I < 3; ++I)
    if (directVariable(Set->getArg(I)) != Function.getParamDecl(I))
      return false;

  // Dispatch uses type's fixed setter after checking the receiver and slot.
  // The key stays live through the call. A null value requests deletion.
  Out.insert(Verified.begin(), Verified.end());
  Out.insert(Attached);
  Out.insert(Check);
  Out.insert(Address->getSubExpr()->IgnoreParenImpCasts());
  Out.insert(Address);
  Out.insert(Lookup);
  Out.insert(Set);
  return true;
}

static bool proveAllocationAdapter(const FunctionDecl &Function, const CompoundStmt &Body,
                                   llvm::SmallPtrSetImpl<const Expr *> &Out) {
  const ASTContext &Ctx = Function.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Body.size() != 4 || Function.getNumParams() != 1 ||
      !isCPythonPointer(Function.getParamDecl(0)->getType(), SM, "_typeobject") ||
      !isCPythonPointer(Function.getReturnType(), SM, "_object"))
    return false;
  auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Decl = dyn_cast<DeclStmt>(Items[1]);
  const auto *Slot = Decl && Decl->isSingleDecl() ? dyn_cast<VarDecl>(Decl->getSingleDecl()) : nullptr;
  if (!Attached || !Slot || Slot->hasAttrs() || !Slot->getType().isConstQualified() ||
      Slot->getType().isVolatileQualified() || Slot->getStorageDuration() != SD_Automatic)
    return false;
  const CallExpr *Lookup = directCall(Slot->getInit());
  if (!Lookup || Lookup->getNumArgs() != 1 || directVariable(Lookup->getArg(0)) != Function.getParamDecl(0))
    return false;
  const FunctionDecl *Getter = Lookup->getDirectCallee();
  if (!Getter || adapterKind(*Getter) != AdapterKind::TypeSlot)
    return false;
  const auto *GetterBody = dyn_cast_or_null<CompoundStmt>(Getter->getBody());
  if (!GetterBody || GetterBody->size() != 1)
    return false;
  const Expr *GetterResult = returnedValue(*GetterBody->body_begin());
  llvm::SmallPtrSet<const Expr *, 4> Verified;
  if (!GetterResult || !proveSlotBody(*Getter, GetterResult, Verified, "allocfunc"))
    return false;
  Verified.clear();
  if (!proveMissingAllocator(dyn_cast<IfStmt>(Items[2]), Slot, Ctx, Verified))
    return false;
  const CallExpr *Allocate = directCall(returnedValue(Items[3]));
  if (!Allocate || Allocate->getDirectCallee() || Allocate->getNumArgs() != 2 ||
      directVariable(Allocate->getCallee()) != Slot ||
      directVariable(Allocate->getArg(0)) != Function.getParamDecl(0) ||
      !isInteger(Allocate->getArg(1), 0))
    return false;
  // The slot and the argument refer to the same live type. Dispatch follows
  // the null test, and the zero item count cannot overrun the ABI size field.
  // The allocation slot yields a new reference on its normal return path.
  Out.insert(Verified.begin(), Verified.end());
  Out.insert(Attached);
  Out.insert(Lookup);
  Out.insert(Allocate);
  return true;
}

static bool isTerminatingCall(const CallExpr *Call, const ASTContext &Ctx) {
  const FunctionDecl *FD = Call ? Call->getDirectCallee() : nullptr;
  if (!FD || Call->getNumArgs() || !FD->getIdentifier() ||
      FD->getName() != "terminate" || !FD->isInStdNamespace() ||
      !FD->isNoReturn())
    return false;
  for (const auto *Decl : FD->redecls())
    if (!Ctx.getSourceManager().isInSystemHeader(Decl->getLocation()))
      return false;
  return true;
}

static bool proveFinalizationAdapter(const FunctionDecl &Function,
                                     const CompoundStmt &Body,
                                     llvm::SmallPtrSetImpl<const Expr *> &Out) {
  const ASTContext &Ctx = Function.getASTContext();
  if (Body.size() != 3 || Function.getNumParams() != 1 ||
      !isCPythonPointer(Function.getParamDecl(0)->getType(), Ctx.getSourceManager(), "_object") ||
      !Function.getReturnType()->isVoidType())
    return false;
  auto Items = Body.body_begin();
  const auto *Decl = dyn_cast<DeclStmt>(Items[0]);
  const auto *Slot = Decl && Decl->isSingleDecl() ? dyn_cast<VarDecl>(Decl->getSingleDecl()) : nullptr;
  if (!Slot || Slot->hasAttrs() || !Slot->getType().isConstQualified() ||
      Slot->getType().isVolatileQualified() || Slot->getStorageDuration() != SD_Automatic)
    return false;
  const CallExpr *Lookup = directCall(Slot->getInit());
  if (!Lookup || Lookup->getNumArgs() != 1)
    return false;
  const FunctionDecl *Getter = Lookup->getDirectCallee();
  const CallExpr *DynamicType = directCall(Lookup->getArg(0));
  const ParmVarDecl *Input = Function.getParamDecl(0);
  if (!Getter || adapterKind(*Getter) != AdapterKind::TypeSlot ||
      !DynamicType || !fromCPython(*DynamicType, Ctx, "object.h") ||
      DynamicType->getDirectCallee()->getName() != "Py_TYPE" || DynamicType->getNumArgs() != 1 ||
      directVariable(DynamicType->getArg(0)) != Input ||
      !isCPythonPointer(DynamicType->getType(), Ctx.getSourceManager(), "_typeobject"))
    return false;
  const auto *GetterBody = dyn_cast_or_null<CompoundStmt>(Getter->getBody());
  if (!GetterBody || GetterBody->size() != 1)
    return false;
  const Expr *GetterResult = returnedValue(*GetterBody->body_begin());
  llvm::SmallPtrSet<const Expr *, 4> Verified;
  if (!GetterResult || !proveSlotBody(*Getter, GetterResult, Verified, "freefunc"))
    return false;
  const auto *Guard = dyn_cast<IfStmt>(Items[1]);
  if (!Guard || Guard->getInit() || Guard->getConditionVariable() || Guard->getElse() ||
      Guard->isConstexpr() || Guard->isConsteval())
    return false;
  const auto *Test = dyn_cast<UnaryOperator>(Guard->getCond()->IgnoreParenImpCasts());
  const CallExpr *MissingSlot = directCall(Guard->getThen());
  if (!Test || Test->getOpcode() != UO_LNot || directVariable(Test->getSubExpr()) != Slot ||
      !isTerminatingCall(MissingSlot, Ctx))
    return false;
  const CallExpr *Free = directCall(Items[2]);
  if (!Free || Free->getDirectCallee() || Free->getNumArgs() != 1 ||
      directVariable(Free->getCallee()) != Slot || directVariable(Free->getArg(0)) != Input)
    return false;
  // The slot belongs to the allocation's actual type, and the same instance
  // is passed once, after proving the slot non-null. No statement can use
  // the destroyed allocation after the call. Call sites still need to supply
  // a finalization claim rather than a live borrowed or strong PyObject.
  Out.insert(DynamicType);
  Out.insert(Lookup);
  Out.insert(MissingSlot);
  Out.insert(Free);
  return true;
}

struct ModuleStateContract {
  const VarDecl *Identity;
  QualType State;
  bool Token;
};

static const BinaryOperator *nullReturnGuard(const Stmt *Stmt, BinaryOperatorKind Op) {
  const auto *Guard = dyn_cast<IfStmt>(Stmt);
  if (!Guard || Guard->getInit() || Guard->getConditionVariable() ||
      Guard->getElse() || Guard->isConstexpr() || Guard->isConsteval())
    return nullptr;
  const Expr *Returned = returnedValue(Guard->getThen());
  if (!Returned || !isNullLiteral(Returned))
    return nullptr;
  const auto *Test = dyn_cast<BinaryOperator>(Guard->getCond()->IgnoreParenImpCasts());
  return Test && Test->getOpcode() == Op ? Test : nullptr;
}

static const UnaryOperator *addressExpression(const Expr *E) {
  const auto *Address = dyn_cast<UnaryOperator>(E->IgnoreParenImpCasts());
  return Address && Address->getOpcode() == UO_AddrOf ? Address : nullptr;
}

static const CallExpr *moduleAPI(const Expr *E, const ParmVarDecl *Module,
                                 StringRef Name, unsigned Arity) {
  const auto *Call = directCall(E);
  return Call && Call->getNumArgs() == Arity &&
                 fromCPython(*Call, Module->getASTContext(), "moduleobject.h") &&
                 Call->getDirectCallee()->getName() == Name &&
                 directVariable(Call->getArg(0)) == Module
             ? Call
             : nullptr;
}

static std::optional<ModuleStateContract>
proveModuleStateAdapter(const FunctionDecl &Fn, const CompoundStmt &Body,
                       llvm::SmallPtrSetImpl<const Expr *> &Out) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 1 || (Body.size() != 3 && Body.size() != 5))
    return std::nullopt;
  const ParmVarDecl *Module = Fn.getParamDecl(0);
  const auto *Pointer = Fn.getReturnType()->getAs<PointerType>();
  if (!Pointer || !isCPythonPointer(Module->getType(), SM, "_object"))
    return std::nullopt;
  const QualType State = Pointer->getPointeeType();
  const auto *Record = State->getAsCXXRecordDecl();
  if (!Record || State.hasQualifiers() || !Record->getDefinition() ||
      !Record->hasTrivialDefaultConstructor() || !Record->hasTrivialDestructor() ||
      !Record->isStandardLayout() ||
      !Module->hasAttr<LifetimeBoundAttr>() ||
      Ctx.getTypeAlign(State) > Ctx.getTargetInfo().getNewAlign())
    return std::nullopt;
  auto Items = Body.body_begin();
  const auto *NonNull = nullReturnGuard(Items[0], BO_EQ);
  if (!NonNull || directVariable(NonNull->getLHS()) != Module ||
      !isNullLiteral(NonNull->getRHS()))
    return std::nullopt;
  const bool UsesToken = Body.size() == 5;
  const auto *IdentityTest = nullReturnGuard(Items[Body.size() - 2], BO_NE);
  const auto *IdentityAddress = IdentityTest ? addressExpression(IdentityTest->getRHS()) : nullptr;
  const auto *Identity = IdentityAddress ? directVariable(IdentityAddress->getSubExpr()) : nullptr;
  if (!Identity || !Identity->hasGlobalStorage() || Identity->isLocalVarDecl() ||
      Identity->getTLSKind() != VarDecl::TLS_None)
    return std::nullopt;
  const Expr *Result = returnedValue(Items[Body.size() - 1]);
  const auto *Cast = Result ? dyn_cast<CXXStaticCastExpr>(Result->IgnoreParenImpCasts()) : nullptr;
  const auto *StateCall = Cast ? moduleAPI(Cast->getSubExpr(), Module, "PyModule_GetState", 1) : nullptr;
  if (!StateCall || Cast->getCastKind() != CK_BitCast ||
      !Ctx.hasSameType(Cast->getType(), Fn.getReturnType()) ||
      !Ctx.hasSameType(StateCall->getType(), Ctx.VoidPtrTy))
    return std::nullopt;
  if (UsesToken) {
    const auto *Decl = dyn_cast<DeclStmt>(Items[1]);
    const auto *Token = Decl && Decl->isSingleDecl() ? dyn_cast<VarDecl>(Decl->getSingleDecl()) : nullptr;
    const auto *TokenTest = nullReturnGuard(Items[2], BO_NE);
    const auto *ReadToken = TokenTest ? moduleAPI(TokenTest->getLHS(), Module, "PyModule_GetToken", 2) : nullptr;
    const auto *TokenAddress = ReadToken ? addressExpression(ReadToken->getArg(1)) : nullptr;
    if (!Token || !TokenAddress || !Identity->isConstexpr() ||
        !Ctx.hasSameType(Token->getType(), Ctx.VoidPtrTy) || !isNullLiteral(Token->getInit()) ||
        !isInteger(TokenTest->getRHS(), 0) || directVariable(TokenAddress->getSubExpr()) != Token ||
        directVariable(IdentityTest->getLHS()) != Token)
      return std::nullopt;
    Out.insert(TokenAddress);
    Out.insert(ReadToken);
  } else {
    const auto *Definition = moduleAPI(IdentityTest->getLHS(), Module, "PyModule_GetDef", 1);
    if (!Definition || !isCPythonPointer(Definition->getType(), SM, "PyModuleDef"))
      return std::nullopt;
    Out.insert(Definition);
  }
  Out.insert(Cast);
  Out.insert(StateCall);
  Out.insert(IdentityAddress);
  return ModuleStateContract{Identity->getCanonicalDecl(), State, UsesToken};
}

static const CallExpr *freeEntryCall(const FunctionDecl &Fn, const CompoundStmt &Body,
                                     llvm::SmallPtrSetImpl<const Expr *> &Out) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 1 || Body.size() < 3 || Fn.isVariadic() ||
      Fn.getStorageClass() != SC_Static || !Fn.getReturnType()->isVoidType() ||
      !isCPythonPointer(Fn.getParamDecl(0)->getType(), SM, "_object"))
    return nullptr;
  auto Tail = Body.body_end() - 3;
  const auto *Decl = dyn_cast<DeclStmt>(Tail[0]);
  const auto *Type = Decl && Decl->isSingleDecl() ? dyn_cast<VarDecl>(Decl->getSingleDecl()) : nullptr;
  const CallExpr *Capture = Type ? directCall(Type->getInit()) : nullptr;
  const auto *Release = directCall(Tail[1]);
  const auto *Callee = Release ? Release->getDirectCallee() : nullptr;
  const auto *Drop = directCall(Tail[2]);
  const auto *Convert = Drop && Drop->getNumArgs() == 1
                            ? dyn_cast<CXXReinterpretCastExpr>(Drop->getArg(0)->IgnoreParenImpCasts())
                            : nullptr;
  if (!Type || !Type->getType().isConstQualified() || !Capture ||
      !fromCPython(*Capture, Ctx, "object.h") || Capture->getDirectCallee()->getName() != "Py_TYPE" ||
      !isCPythonPointer(Capture->getType(), SM, "_typeobject") || Capture->getNumArgs() != 1 ||
      directVariable(Capture->getArg(0)) != Fn.getParamDecl(0) ||
      !Callee || adapterKind(*Callee) != AdapterKind::Finalize || Release->getNumArgs() != 1 ||
      directVariable(Release->getArg(0)) != Fn.getParamDecl(0) ||
      !clang::safe_cxx::cpython::hasProvenCPythonAdapter(*Callee) ||
      !Convert || !Drop->getDirectCallee() || Drop->getDirectCallee()->getName() != "Py_DecRef" ||
      operation(Drop, Ctx) != Operation::Consume || directVariable(Convert->getSubExpr()) != Type)
    return nullptr;

  // Cleanup before this sequence remains subject to ordinary checking.
  // The actual heap type's claim remains live until instance storage is freed.
  // No operation after the transfer can access the instance.
  Out.insert(Capture);
  Out.insert(Release);
  Out.insert(Convert);
  Out.insert(Drop);
  return Release;
}

static bool exactSizeOf(const Expr *E, QualType Layout, const ASTContext &Ctx) {
  E = E->IgnoreParenImpCasts();
  if (const auto *Cast = dyn_cast<ExplicitCastExpr>(E)) {
    if (Cast->getCastKind() != CK_IntegralCast && Cast->getCastKind() != CK_NoOp)
      return false;
    E = Cast->getSubExpr()->IgnoreParenImpCasts();
  }
  const auto *Size = dyn_cast<UnaryExprOrTypeTraitExpr>(E);
  return Size && Size->getKind() == UETT_SizeOf && Size->isArgumentType() &&
         Ctx.hasSameType(Size->getArgumentType(), Layout);
}

static bool exactSlotID(const Expr *E, unsigned Expected, const SourceManager &SM) {
  const auto *Id = dyn_cast<IntegerLiteral>(E->IgnoreParenImpCasts());
  return Id && Id->getValue().getActiveBits() <= 16 &&
         Id->getValue().getZExtValue() == Expected &&
         (inCPythonHeaders(SM, Id->getLocation(), "typeslots.h") ||
          inCPythonHeaders(SM, Id->getLocation(), "slots_generated.h"));
}

static const InitListExpr *initializedList(const VarDecl &Var) {
  const auto *Init = Var.getAnyInitializer();
  return Init ? dyn_cast<InitListExpr>(Init->IgnoreParenImpCasts()) : nullptr;
}

static std::optional<bool> matchModuleSlots(const InitListExpr &Table,
                                           const ModuleStateContract &Contract) {
  const ASTContext &Ctx = Contract.Identity->getASTContext();
  const auto &SM = Ctx.getSourceManager();
  unsigned NumTokens = 0;
  unsigned NumSizes = 0;
  bool UsesIdentity = false;
  bool MatchingSize = false;
  for (const Expr *Entry : Table.inits()) {
    const auto *Slot = dyn_cast<InitListExpr>(Entry->IgnoreParenImpCasts());
    if (!Slot || Slot->getNumInits() != 4)
      continue;
    const bool SizeSlot = exactSlotID(Slot->getInit(0), 102, SM);
    if (!SizeSlot && !exactSlotID(Slot->getInit(0), 110, SM))
      continue;
    const auto *Payload = dyn_cast<InitListExpr>(Slot->getInit(3)->IgnoreParenImpCasts());
    const auto *Field = Payload ? Payload->getInitializedFieldInUnion() : nullptr;
    const Expr *Value = Field && Payload->getNumInits() == 1
                            ? Payload->getInit(0)->IgnoreParenImpCasts() : nullptr;
    if (SizeSlot) {
      ++NumSizes;
      MatchingSize = Value && Field->getName() == "sl_size" &&
                     exactSizeOf(Value, Contract.State, Ctx);
    } else {
      ++NumTokens;
      if (const auto *Cast = dyn_cast_or_null<CStyleCastExpr>(Value))
        Value = Cast->getSubExpr()->IgnoreParenImpCasts();
      const auto *Address = Value ? addressExpression(Value) : nullptr;
      const auto *Token = Address ? directVariable(Address->getSubExpr()) : nullptr;
      UsesIdentity |= Token && Field->getName() == "sl_ptr" &&
                      Token->getCanonicalDecl() == Contract.Identity;
    }
  }
  if (!UsesIdentity)
    return std::nullopt;
  return NumTokens == 1 && NumSizes == 1 && MatchingSize;
}
StringRef sdkRecordName(QualType Type, const SourceManager &SM) {
  if (Type.isNull()) return {};
  const auto *Record = Type->getAsRecordDecl();
  if (!Record || !inCPythonHeaders(SM, Record->getLocation()))
    return {};
  if (const auto *Alias = Record->getTypedefNameForAnonDecl())
    return inCPythonHeaders(SM, Alias->getLocation()) ? Alias->getName() : StringRef{};
  return Record->getIdentifier() ? Record->getName() : StringRef{};
}

const DeclRefExpr *sdkSlotReference(const Expr *E) {
  E = E ? E->IgnoreParenImpCasts() : nullptr;
  if (const auto *Erase = dyn_cast_or_null<ExplicitCastExpr>(E)) {
    if (Erase->getCastKind() != CK_BitCast && Erase->getCastKind() != CK_NoOp)
      return nullptr;
    E = Erase->getSubExpr()->IgnoreParenImpCasts();
  }
  if (const auto *Address = E ? addressExpression(E) : nullptr)
    E = Address->getSubExpr()->IgnoreParenImpCasts();
  return dyn_cast_or_null<DeclRefExpr>(E);
}

struct GCParameters {
  const ParmVarDecl *Visit;
  const ParmVarDecl *Context;
};

std::optional<GCParameters> gcParameters(const FunctionDecl &Fn) {
  if (!hasMarker(Fn, "safe_cxx.cpython.gc_traverse") || Fn.isVariadic() ||
      Fn.getNumParams() < 2 || Fn.getNumParams() > 3)
    return std::nullopt;
  const ASTContext &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  if (!Ctx.hasSameType(Fn.getReturnType(), Ctx.IntTy))
    return std::nullopt;
  if (const auto *Method = dyn_cast<CXXMethodDecl>(&Fn); Method && Method->isVirtual())
    return std::nullopt;
  unsigned N = Fn.getNumParams();
  if (N == 3 && !isCPythonPointer(Fn.getParamDecl(0)->getType(), SM, "_object"))
    return std::nullopt;
  const auto *Visit = Fn.getParamDecl(N - 2);
  const auto *Context = Fn.getParamDecl(N - 1);
  if (!Visit->getTypeSourceInfo())
    return std::nullopt;
  TypeLoc Written = Visit->getTypeSourceInfo()->getTypeLoc();
  auto Alias = Written.getAs<TypedefTypeLoc>();
  if (!Alias || Alias.getDecl()->getName() != "visitproc" ||
      !inCPythonHeaders(SM, Alias.getDecl()->getLocation(), "object.h") ||
      !Ctx.hasSameType(Context->getType(), Ctx.VoidPtrTy))
    return std::nullopt;
  return GCParameters{Visit, Context};
}

class GCOperationCollector : public RecursiveASTVisitor<GCOperationCollector> {
  const FunctionDecl &Fn;
  const ASTContext &Ctx;
  const SourceManager &SM;
  const GCParameters Params;
  llvm::SmallPtrSetImpl<const Expr *> &Operations;
  unsigned LambdaDepth = 0;

  void acceptReference(const Expr *E) {
    if (const auto *Ref = dyn_cast<DeclRefExpr>(E->IgnoreParenImpCasts()))
      Operations.insert(Ref);
  }

  void checkBorrow(const Expr *E) {
    const auto *Call = directCall(E);
    if (!Call || Call->getNumArgs() > 1)
      return;
    if (fromCPython(*Call, Ctx, "object.h") &&
        Call->getDirectCallee()->getName() == "Py_TYPE" &&
        Call->getNumArgs() == 1 && Fn.getNumParams() == 3 &&
        directVariable(Call->getArg(0)) == Fn.getParamDecl(0) &&
        isCPythonPointer(Call->getType(), SM, "_typeobject")) {
      Operations.insert(Call);
      return;
    }
    const auto *Member = dyn_cast<CXXMemberCallExpr>(Call);
    const auto *Method = Member ? Member->getMethodDecl() : nullptr;
    if (!Method || !Method->getIdentifier() || Method->getName() != "get")
      return;
    if (clang::safe_cxx::cpython::isProvenReferenceMember(*Method))
      Operations.insert(Call);
  }

public:
  llvm::SmallVector<const DeclRefExpr *, 8> ParameterUses;

  GCOperationCollector(const FunctionDecl &Fn, GCParameters Params,
                       llvm::SmallPtrSetImpl<const Expr *> &Operations)
      : Fn(Fn), Ctx(Fn.getASTContext()), SM(Ctx.getSourceManager()),
        Params(Params), Operations(Operations) {}

  bool VisitDeclRefExpr(DeclRefExpr *E) {
    if (E->getDecl() == Params.Visit || E->getDecl() == Params.Context)
      ParameterUses.push_back(E);
    return true;
  }

  bool TraverseLambdaExpr(LambdaExpr *E) {
    ++LambdaDepth;
    const bool Result = RecursiveASTVisitor::TraverseLambdaExpr(E);
    --LambdaDepth;
    return Result;
  }

  bool VisitCallExpr(CallExpr *E) {
    if (LambdaDepth) return true;
    const auto *Target = E->getDirectCallee();
    if (!Target || !gcParameters(*Target) || E->getNumArgs() < 2)
      return true;
    const unsigned N = E->getNumArgs();
    if (directVariable(E->getArg(N - 2)) == Params.Visit &&
        directVariable(E->getArg(N - 1)) == Params.Context) {
      Operations.insert(E);
      acceptReference(E->getArg(N - 2));
      acceptReference(E->getArg(N - 1));
    }
    return true;
  }

  bool VisitDoStmt(DoStmt *E) {
    // Match the actual SDK macro. The borrowed value must already be a
    // CPython object or type pointer; the macro cannot forge a loan from a
    // caller-selected cast, and its nonzero visitor status must be returned.
    if (LambdaDepth || !E->getDoLoc().isMacroID() ||
        !inCPythonHeaders(SM, E->getDoLoc(), "objimpl.h") ||
        !isInteger(E->getCond(), 0))
      return true;
    const auto *Loop = dyn_cast<CompoundStmt>(E->getBody());
    const auto *Guard = Loop && Loop->size() == 1 ? dyn_cast<IfStmt>(Loop->body_front()) : nullptr;
    const auto *Then = Guard ? dyn_cast<CompoundStmt>(Guard->getThen()) : nullptr;
    if (!Guard || Guard->getElse() || !Then || Then->size() != 2)
      return true;
    auto Items = Then->body_begin();
    const auto *Decl = dyn_cast<DeclStmt>(Items[0]);
    const auto *Status = Decl && Decl->isSingleDecl() ? dyn_cast<VarDecl>(Decl->getSingleDecl()) : nullptr;
    const auto *Call = Status ? directCall(Status->getInit()) : nullptr;
    const auto *Error = dyn_cast<IfStmt>(Items[1]);
    const Expr *Returned = Error ? returnedValue(Error->getThen()) : nullptr;
    if (!Call || Call->getDirectCallee() || Call->getNumArgs() != 2 ||
        directVariable(Call->getCallee()) != Params.Visit ||
        directVariable(Call->getArg(1)) != Params.Context ||
        !Error || Error->getElse() || directVariable(Error->getCond()) != Status ||
        !Returned || directVariable(Returned) != Status)
      return true;
    const auto *Casted = dyn_cast<CStyleCastExpr>(Call->getArg(0)->IgnoreParenImpCasts());
    if (!Casted || !inCPythonHeaders(SM, Casted->getBeginLoc()) ||
        !isCPythonPointer(Casted->getType(), SM, "_object"))
      return true;
    const Expr *Borrow = Casted->getSubExpr()->IgnoreParenImpCasts();
    if (!isCPythonPointer(Borrow->getType(), SM, "_object") &&
        !isCPythonPointer(Borrow->getType(), SM, "_typeobject"))
      return true;
    Operations.insert(Call);
    Operations.insert(Casted);
    acceptReference(Call->getCallee());
    acceptReference(Call->getArg(1));
    checkBorrow(Borrow);
    if (const auto *Test = dyn_cast<ImplicitCastExpr>(Guard->getCond()->IgnoreParens()))
      checkBorrow(Test->getSubExpr());
    return true;
  }
};

bool collectGCOperations(const FunctionDecl &Fn,
                         llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto Params = gcParameters(Fn);
  if (!Params || !Fn.getBody())
    return false;
  llvm::SmallPtrSet<const Expr *, 16> Local;
  GCOperationCollector Scan(Fn, *Params, Local);
  Scan.TraverseStmt(Fn.getBody());
  for (const DeclRefExpr *Use : Scan.ParameterUses)
    if (!Local.contains(Use))
      return false;
  Operations.insert(Local.begin(), Local.end());
  return true;
}

const Expr *sdkOpaqueOperand(const Expr *E) {
  E = E ? E->IgnoreParenImpCasts() : nullptr;
  for (; const auto *Cast = dyn_cast_or_null<ExplicitCastExpr>(E);) {
    if (Cast->getCastKind() != CK_BitCast && Cast->getCastKind() != CK_NoOp)
      return nullptr;
    E = Cast->getSubExpr()->IgnoreParenImpCasts();
  }
  return E;
}

const FunctionProtoType *pointedPrototype(QualType Type) {
  const auto *Pointer = Type->getAs<PointerType>();
  return Pointer ? Pointer->getPointeeType()->getAs<FunctionProtoType>() : nullptr;
}

const FunctionProtoType *sdkPrototype(ASTContext &Ctx, StringRef Name) {
  auto Lookup = Ctx.getTranslationUnitDecl()->lookup(DeclarationName(&Ctx.Idents.get(Name)));
  for (const NamedDecl *Candidate : Lookup) {
    const auto *Alias = dyn_cast<TypedefNameDecl>(Candidate);
    if (Alias && inCPythonHeaders(Ctx.getSourceManager(), Alias->getLocation()))
      return pointedPrototype(Alias->getUnderlyingType());
  }
  return nullptr;
}

const FunctionProtoType *tableCallbackPrototype(const Expr *E) {
  E = sdkOpaqueOperand(E);
  if (!E)
    return nullptr;
  if (const auto *Address = addressExpression(E))
    E = Address->getSubExpr()->IgnoreParenImpCasts();
  if (const auto *Ref = dyn_cast<DeclRefExpr>(E))
    if (const auto *Function = dyn_cast<FunctionDecl>(Ref->getDecl()))
      return Function->getType()->getAs<FunctionProtoType>();

  // Only the builtin conversion of a captureless lambda can create a
  // function pointer while evaluating a table initializer.
  const auto *Plus = dyn_cast<UnaryOperator>(E);
  if (!Plus || Plus->getOpcode() != UO_Plus)
    return nullptr;
  const auto *Call = dyn_cast<CXXMemberCallExpr>(Plus->getSubExpr()->IgnoreParenImpCasts());
  const auto *Conversion = Call ? dyn_cast_or_null<CXXConversionDecl>(Call->getDirectCallee()) : nullptr;
  const CXXRecordDecl *Closure = Conversion ? Conversion->getParent() : nullptr;
  if (!Closure || !Conversion->isImplicit() || !Closure->isLambda() ||
      Closure->capture_size() || Closure->getLambdaCaptureDefault() != LCD_None)
    return nullptr;
  return pointedPrototype(E->getType());
}

bool matchesSDKCallback(const FunctionProtoType *Actual, const FunctionProtoType *Expected,
                        const ASTContext &Ctx) {
  if (!Actual || !Expected || Actual->isVariadic() ||
      Actual->getNumParams() != Expected->getNumParams() ||
      Actual->getCallConv() != Expected->getCallConv() ||
      !Ctx.hasSameType(Actual->getReturnType(), Expected->getReturnType()))
    return false;
  for (unsigned I = 0; I < Actual->getNumParams(); ++I)
    if (!Ctx.hasSameUnqualifiedType(Actual->getParamType(I), Expected->getParamType(I)))
      return false;
  return true;
}

bool tableCallback(const Expr *E, ASTContext &Ctx, StringRef Prototype) {
  return matchesSDKCallback(tableCallbackPrototype(E), sdkPrototype(Ctx, Prototype), Ctx);
}

bool literalTableString(const Expr *E) {
  if (!E) return false;
  E = E->IgnoreParenImpCasts();
  if (const auto *Cast = dyn_cast<CXXConstCastExpr>(E))
    E = Cast->getSubExpr()->IgnoreParenImpCasts();
  const auto *String = dyn_cast<StringLiteral>(E);
  return String && String->isOrdinary();
}

std::optional<unsigned> tableInteger(const Expr *E, const ASTContext &Ctx) {
  Expr::EvalResult Result;
  if (!E->EvaluateAsInt(Result, Ctx) || Result.Val.getInt().isNegative() ||
      Result.Val.getInt().getActiveBits() > 16)
    return std::nullopt;
  return Result.Val.getInt().getZExtValue();
}

bool sdkDefinitionConstant(const Expr *E, const SourceManager &SM,
                           bool IsInterpreterSlot) {
  if (const auto *Transport = dyn_cast<CStyleCastExpr>(E->IgnoreParenImpCasts());
      Transport && Transport->getCastKind() == CK_NoOp &&
      inCPythonHeaders(SM, Transport->getBeginLoc(), "slots.h"))
    E = Transport->getSubExpr();
  const auto *Cast = dyn_cast<CStyleCastExpr>(E->IgnoreParenImpCasts());
  return Cast && inCPythonHeaders(SM, Cast->getBeginLoc(), "moduleobject.h") &&
         (isInteger(Cast->getSubExpr(), 0) || isInteger(Cast->getSubExpr(), 1) ||
          (IsInterpreterSlot && isInteger(Cast->getSubExpr(), 2)));
}

bool matchesTypeSpec(const VarDecl &Var) {
  return sdkRecordName(Var.getType(), Var.getASTContext().getSourceManager()) == "PyType_Spec";
}

bool tableDeclaration(const VarDecl &Var) {
  return hasMarker(Var, "safe_cxx.cpython.static_table") ||
         (Var.hasGlobalStorage() && matchesTypeSpec(Var));
}

std::optional<unsigned> typeSpecAPIPosition(const CallExpr &Call) {
  const auto *FD = Call.getDirectCallee();
  if (!FD || !fromCPython(Call, FD->getASTContext(), "object.h"))
    return std::nullopt;
  const StringRef Name = FD->getName();
  if (Name == "PyType_FromSpec" || Name == "PyType_FromSpecWithBases") return 0;
  if (Name == "PyType_FromModuleAndSpec") return 1;
  if (Name == "PyType_FromMetaclass") return 2;
  return std::nullopt;
}

const DeclRefExpr *typeSpecValueReference(const Expr *E) {
  E = E->IgnoreParenImpCasts();
  if (const auto *Copy = dyn_cast<CXXConstructExpr>(E)) {
    if (Copy->getNumArgs() != 1 || !Copy->getConstructor()->isCopyConstructor() ||
        !Copy->getConstructor()->isImplicit())
      return nullptr;
    E = Copy->getArg(0)->IgnoreParenImpCasts();
  }
  return dyn_cast<DeclRefExpr>(E);
}

class TypeSpecConsumerCheck : public RecursiveASTVisitor<TypeSpecConsumerCheck> {
  const ParmVarDecl &Param;
  llvm::SmallPtrSetImpl<const ParmVarDecl *> &Active;
  llvm::SmallPtrSet<const DeclRefExpr *, 4> Allowed;
  llvm::SmallVector<const DeclRefExpr *, 4> Uses;
  unsigned LambdaDepth = 0;
  bool ConstructsType = false;

public:
  TypeSpecConsumerCheck(const ParmVarDecl &Param,
                       llvm::SmallPtrSetImpl<const ParmVarDecl *> &Active)
      : Param(Param), Active(Active) {}

  bool TraverseLambdaExpr(LambdaExpr *E) {
    ++LambdaDepth;
    const bool Result = RecursiveASTVisitor::TraverseLambdaExpr(E);
    --LambdaDepth;
    return Result;
  }

  bool VisitDeclRefExpr(DeclRefExpr *E) {
    if (E->getDecl() == &Param)
      Uses.push_back(E);
    return true;
  }

  bool VisitBinaryOperator(BinaryOperator *E) {
    if (LambdaDepth || E->getOpcode() != BO_Assign)
      return true;
    const auto *Member = dyn_cast<MemberExpr>(E->getLHS()->IgnoreParenImpCasts());
    const auto *Ref = Member ? typeSpecValueReference(Member->getBase()) : nullptr;
    if (Ref && Ref->getDecl() == &Param && Member->getMemberDecl()->getName() == "name")
      Allowed.insert(Ref);
    return true;
  }

  bool VisitCallExpr(CallExpr *E) {
    if (LambdaDepth)
      return true;
    if (const auto Position = typeSpecAPIPosition(*E)) {
      if (*Position >= E->getNumArgs()) return true;
      const auto *Address = addressExpression(E->getArg(*Position));
      const auto *Ref = Address ? sdkSlotReference(Address) : nullptr;
      if (Ref && Ref->getDecl() == &Param) {
        Allowed.insert(Ref);
        ConstructsType = true;
      }
      return true;
    }
    const auto *Callee = E->getDirectCallee();
    if (!Callee)
      return true;
    for (unsigned I = 0; I < E->getNumArgs() && I < Callee->getNumParams(); ++I) {
      const auto *Ref = typeSpecValueReference(E->getArg(I));
      if (Ref && Ref->getDecl() == &Param && verifies(*Callee, I, Active)) {
        Allowed.insert(Ref);
        ConstructsType = true;
      }
    }
    return true;
  }

  static bool verifies(const FunctionDecl &Fn, unsigned Position,
                       llvm::SmallPtrSetImpl<const ParmVarDecl *> &Active) {
    const auto *Def = Fn.getDefinition();
    if (!Def || Position >= Def->getNumParams() || Active.size() == 8)
      return false;
    const ParmVarDecl *Parameter = Def->getParamDecl(Position);
    if (!matchesTypeSpec(*Parameter) || !Active.insert(Parameter).second)
      return false;
    TypeSpecConsumerCheck Scan(*Parameter, Active);
    Scan.TraverseStmt(Def->getBody());
    Active.erase(Parameter);
    return Scan.ConstructsType && llvm::all_of(Scan.Uses, [&](const DeclRefExpr *Use) {
      return Scan.Allowed.contains(Use);
    });
  }
};

struct WeakListLayout {
  int64_t Size;
  bool Relative;
};

std::optional<WeakListLayout> weakListLayout(const InitListExpr &Entry, ASTContext &Ctx) {
  const auto &SM = Ctx.getSourceManager();
  if (Entry.getNumInits() != 5 || !literalTableString(Entry.getInit(0)) ||
      !isNullLiteral(Entry.getInit(4)))
    return std::nullopt;
  const Expr *Name = Entry.getInit(0)->IgnoreParenImpCasts();
  if (const auto *Cast = dyn_cast<CXXConstCastExpr>(Name))
    Name = Cast->getSubExpr()->IgnoreParenImpCasts();
  const auto *String = dyn_cast<StringLiteral>(Name);
  const auto Kind = tableInteger(Entry.getInit(1), Ctx);
  const auto Flags = tableInteger(Entry.getInit(3), Ctx);
  const auto *Offset = dyn_cast<OffsetOfExpr>(Entry.getInit(2)->IgnoreParenImpCasts());
  if (!String || String->getString() != "__weaklistoffset__" || Kind != 19 ||
      !Flags || (*Flags != 1 && *Flags != 9) ||
      !Offset || Offset->getNumComponents() != 1 ||
      Offset->getComponent(0).getKind() != OffsetOfNode::Field)
    return std::nullopt;
  const FieldDecl *Field = Offset->getComponent(0).getField();
  const QualType Layout = Offset->getTypeSourceInfo()->getType();
  if (!Field || Field->isBitField() || !isCPythonPointer(Field->getType(), SM, "_object") ||
      Layout->getAsRecordDecl() != Field->getParent() || !Field->getParent()->isCompleteDefinition())
    return std::nullopt;
  Expr::EvalResult OffsetValue;
  const auto Size = Ctx.getTypeSizeInChars(Layout);
  const auto PointerSize = Ctx.getTypeSizeInChars(Field->getType());
  const auto PointerAlign = Ctx.getTypeAlignInChars(Field->getType());
  if (!Offset->EvaluateAsInt(OffsetValue, Ctx))
    return std::nullopt;
  const auto Byte = OffsetValue.Val.getInt().getLimitedValue();
  if (Byte > static_cast<uint64_t>((Size - PointerSize).getQuantity()) ||
      Byte % PointerAlign.getQuantity())
    return std::nullopt;
  return WeakListLayout{Size.getQuantity(), *Flags == 9};
}

bool membersFitTypeSpec(const Expr &BasicSize, const Expr &Slots, ASTContext &Ctx) {
  const auto *Ref = sdkSlotReference(&Slots);
  const auto *Table = Ref ? dyn_cast<VarDecl>(Ref->getDecl()) : nullptr;
  const auto *Initializer = Table ? initializedList(*Table) : nullptr;
  if (!Initializer)
    return false;
  const auto &SM = Ctx.getSourceManager();
  for (const Expr *Item : Initializer->inits()) {
    const auto *Entry = dyn_cast<InitListExpr>(Item->IgnoreParenImpCasts());
    if (!Entry || Entry->getNumInits() != 2 || !exactSlotID(Entry->getInit(0), 72, SM))
      continue;
    const auto *MemberRef = sdkSlotReference(Entry->getInit(1));
    const auto *MemberTable = MemberRef ? dyn_cast<VarDecl>(MemberRef->getDecl()) : nullptr;
    const auto *Members = MemberTable ? initializedList(*MemberTable) : nullptr;
    // The only member metadata admitted here is the storage descriptor for
    // CPython's weak reference list. Match it to the containing allocation.
    if (!Members || Members->getNumInits() != 2)
      return false;
    const auto *First = dyn_cast<InitListExpr>(Members->getInit(0)->IgnoreParenImpCasts());
    const auto Layout = First ? weakListLayout(*First, Ctx) : std::nullopt;
    Expr::EvalResult Value;
    if (!Layout || !BasicSize.EvaluateAsInt(Value, Ctx) ||
        Value.Val.getInt().getSignificantBits() > 32 ||
        Value.Val.getInt().getSExtValue() != (Layout->Relative ? -Layout->Size : Layout->Size))
      return false;
  }
  return true;
}

class CPythonTableInitializer {
  ASTContext &Ctx;
  const SourceManager &SM;
  llvm::SmallPtrSetImpl<const DeclRefExpr *> &References;

  static bool textOrNull(const Expr *E) {
    return literalTableString(E) || isNullLiteral(E);
  }

  bool table(const Expr *E, StringRef Name, bool RequireAddress = false) {
    const auto *Ref = sdkSlotReference(E);
    const auto *Var = Ref ? dyn_cast<VarDecl>(Ref->getDecl()) : nullptr;
    if (!Var || !Var->hasGlobalStorage() || Var->getTLSKind() != VarDecl::TLS_None ||
        !hasMarker(*Var, "safe_cxx.cpython.static_table"))
      return false;
    QualType Type = Var->getType();
    if (const auto *Array = Ctx.getAsArrayType(Type))
      Type = Array->getElementType();
    if (sdkRecordName(Type, SM) != Name)
      return false;
    const auto *Operand = sdkOpaqueOperand(E);
    if (RequireAddress && (!Operand || !addressExpression(Operand)))
      return false;
    References.insert(Ref);
    return true;
  }

  bool staticIdentity(const Expr *E) {
    const auto *Operand = sdkOpaqueOperand(E);
    const auto *Address = Operand ? addressExpression(Operand) : nullptr;
    const auto *Var = Address ? directVariable(Address->getSubExpr()) : nullptr;
    // A type token is an identity only. CPython does not dereference it.
    // The normal mutable-global check still applies to reads or writes of
    // the C++ variable supplying that address.
    return Var && Var->hasGlobalStorage() && Var->getTLSKind() == VarDecl::TLS_None &&
           !Var->getType().isVolatileQualified() &&
           Ctx.hasSameUnqualifiedType(Var->getType(), Ctx.CharTy);
  }

  bool constant(const Expr *E) const {
    APValue Value;
    return E->isCXX11ConstantExpr(Ctx, Value);
  }

  bool moduleDef(const InitListExpr &E) {
    if (E.getNumInits() != 9)
      return false;
    const auto *Base = E.getInit(0)->IgnoreParenImpCasts();
    return inCPythonHeaders(SM, Base->getBeginLoc(), "moduleobject.h") &&
           literalTableString(E.getInit(1)) && textOrNull(E.getInit(2)) &&
           constant(E.getInit(3)) &&
           (isNullLiteral(E.getInit(4)) || table(E.getInit(4), "PyMethodDef")) &&
           (isNullLiteral(E.getInit(5)) || table(E.getInit(5), "PyModuleDef_Slot")) &&
           (isNullLiteral(E.getInit(6)) || tableCallback(E.getInit(6), Ctx, "traverseproc")) &&
           (isNullLiteral(E.getInit(7)) || tableCallback(E.getInit(7), Ctx, "inquiry")) &&
           (isNullLiteral(E.getInit(8)) || tableCallback(E.getInit(8), Ctx, "freefunc"));
  }

  bool method(const InitListExpr &E) {
    if (E.getNumInits() != 4 || !literalTableString(E.getInit(0)) || !textOrNull(E.getInit(3)))
      return false;
    const auto Flags = tableInteger(E.getInit(2), Ctx);
    if (!Flags || (*Flags & ~0x2ffu) || (*Flags & 0x30u) == 0x30u)
      return false;
    switch (*Flags & ~0x70u) {
    case 1:
    case 4:
    case 8: return tableCallback(E.getInit(1), Ctx, "PyCFunction");
    case 3: return tableCallback(E.getInit(1), Ctx, "PyCFunctionWithKeywords");
    case 0x80: return tableCallback(E.getInit(1), Ctx, "PyCFunctionFast") ||
                      tableCallback(E.getInit(1), Ctx, "_PyCFunctionFast");
    case 0x82: return tableCallback(E.getInit(1), Ctx, "PyCFunctionFastWithKeywords") ||
                      tableCallback(E.getInit(1), Ctx, "_PyCFunctionFastWithKeywords");
    case 0x282: return tableCallback(E.getInit(1), Ctx, "PyCMethod");
    default: return false;
    }
  }

  bool getset(const InitListExpr &E) {
    return E.getNumInits() == 5 && literalTableString(E.getInit(0)) &&
           (isNullLiteral(E.getInit(1)) || tableCallback(E.getInit(1), Ctx, "getter")) &&
           (isNullLiteral(E.getInit(2)) || tableCallback(E.getInit(2), Ctx, "setter")) &&
           !(isNullLiteral(E.getInit(1)) && isNullLiteral(E.getInit(2))) &&
           textOrNull(E.getInit(3)) && isNullLiteral(E.getInit(4));
  }

  bool legacyTypeSlot(unsigned ID, const Expr *E) {
    switch (ID) {
    case 1:
    case 88: return tableCallback(E, Ctx, "getbufferproc");
    case 2:
    case 89: return tableCallback(E, Ctx, "releasebufferproc");
    case 47: return tableCallback(E, Ctx, "allocfunc");
    case 51: return tableCallback(E, Ctx, "inquiry");
    case 52: return tableCallback(E, Ctx, "destructor");
    case 54: return tableCallback(E, Ctx, "descrgetfunc");
    case 55: return tableCallback(E, Ctx, "descrsetfunc");
    case 56: return literalTableString(sdkOpaqueOperand(E));
    case 58: return tableCallback(E, Ctx, "getattrofunc");
    case 60: return tableCallback(E, Ctx, "initproc");
    case 64: return table(E, "PyMethodDef");
    case 65: return tableCallback(E, Ctx, "newfunc");
    case 69: return tableCallback(E, Ctx, "setattrofunc");
    case 71: return tableCallback(E, Ctx, "traverseproc");
    case 72: return table(E, "PyMemberDef");
    case 73: return table(E, "PyGetSetDef");
    case 74: return tableCallback(E, Ctx, "freefunc");
    case 83: return staticIdentity(E);
    default: return false;
    }
  }

  bool stableModuleSlot(unsigned ID, const InitListExpr &E) {
    if (E.getNumInits() != 4)
      return false;
    const auto Flags = tableInteger(E.getInit(1), Ctx);
    if (!Flags || !isInteger(E.getInit(2)->IgnoreParenImpCasts(), 0)) {
      // The SDK reserves this field in an anonymous union.
      const auto *Zero = dyn_cast<InitListExpr>(E.getInit(2)->IgnoreParenImpCasts());
      if (!Flags || !Zero || (Zero->getNumInits() && !isInteger(Zero->getInit(0), 0)))
        return false;
    }
    const auto *Union = dyn_cast<InitListExpr>(E.getInit(3)->IgnoreParenImpCasts());
    const FieldDecl *Field = Union ? Union->getInitializedFieldInUnion() : nullptr;
    if (!Field || Union->getNumInits() != 1)
      return false;
    const Expr *Value = Union->getInit(0);
    const StringRef Lane = Field->getName();
    switch (ID) {
    case 85: return *Flags == 0 && Lane == "sl_func" && tableCallback(Value, Ctx, "inquiry");
    case 86:
    case 87: return *Flags == 4 && Lane == "sl_ptr" && sdkDefinitionConstant(Value, SM, ID == 86);
    case 100:
    case 101: return *Flags == 6 && Lane == "sl_ptr" && literalTableString(sdkOpaqueOperand(Value));
    case 102: return *Flags == 0 && Lane == "sl_size" && constant(Value);
    case 103: return *Flags == 6 && Lane == "sl_ptr" && table(Value, "PyMethodDef");
    case 104: return *Flags == 0 && Lane == "sl_func" && tableCallback(Value, Ctx, "traverseproc");
    case 105: return *Flags == 0 && Lane == "sl_func" && tableCallback(Value, Ctx, "inquiry");
    case 106: return *Flags == 0 && Lane == "sl_func" && tableCallback(Value, Ctx, "freefunc");
    case 109: return *Flags == 6 && Lane == "sl_ptr" && table(Value, "PyABIInfo", true);
    case 110: return *Flags == 6 && Lane == "sl_ptr" && staticIdentity(Value);
    default: return false;
    }
  }

  bool row(const InitListExpr &E, StringRef Kind, unsigned ID) {
    if (Kind == "PyMethodDef") return method(E);
    if (Kind == "PyGetSetDef") return getset(E);
    if (Kind == "PyMemberDef") return weakListLayout(E, Ctx).has_value();
    if (!inCPythonHeaders(SM, E.getInit(0)->getExprLoc()))
      return false;
    if (Kind == "PySlot") return stableModuleSlot(ID, E);
    if (E.getNumInits() != 2)
      return false;
    if (Kind == "PyType_Slot") return legacyTypeSlot(ID, E.getInit(1));
    if (Kind == "PyModuleDef_Slot") {
      const auto Loc = E.getInit(0)->getExprLoc();
      // CPython 3.15 can assign the unified slot IDs to the classic
      // PyModuleDef_Slot structure as well. Check the SDK spelling of the
      // numeric ID independently from the callback or policy payload.
      if (!inCPythonHeaders(SM, Loc, "moduleobject.h") &&
          !inCPythonHeaders(SM, Loc, "slots_generated.h"))
        return false;
      switch (ID) {
      case 2:
      case 85: return tableCallback(E.getInit(1), Ctx, "inquiry");
      case 3:
      case 86: return sdkDefinitionConstant(E.getInit(1), SM, /*IsInterpreterSlot=*/true);
      case 4:
      case 87: return sdkDefinitionConstant(E.getInit(1), SM, /*IsInterpreterSlot=*/false);
      default: return false;
      }
    }
    return false;
  }

  bool zero(const Expr *E) const {
    if (isNullLiteral(E) || isInteger(E, 0) || isa<ImplicitValueInitExpr>(E))
      return true;
    const auto *List = dyn_cast<InitListExpr>(E->IgnoreParenImpCasts());
    return List && llvm::all_of(List->inits(), [&](const Expr *Item) { return zero(Item); });
  }

public:
  CPythonTableInitializer(ASTContext &C, llvm::SmallPtrSetImpl<const DeclRefExpr *> &Refs)
      : Ctx(C), SM(C.getSourceManager()), References(Refs) {}

  bool verify(const VarDecl &Var, const InitListExpr &Init) {
    QualType Type = Var.getType();
    const auto *Array = Ctx.getAsConstantArrayType(Type);
    if (Array)
      Type = Array->getElementType();
    const StringRef Kind = sdkRecordName(Type, SM);
    if (Kind == "PyModuleDef") return !Array && moduleDef(Init);
    if (Kind == "PyType_Spec")
      return !Array && Init.getNumInits() == 5 && literalTableString(Init.getInit(0)) &&
             constant(Init.getInit(1)) && constant(Init.getInit(2)) && constant(Init.getInit(3)) &&
             table(Init.getInit(4), "PyType_Slot") &&
             membersFitTypeSpec(*Init.getInit(1), *Init.getInit(4), Ctx);
    if (Kind == "PyABIInfo")
      return !Array && inCPythonHeaders(SM, Init.getBeginLoc(), "modsupport.h") &&
             constant(&Init);
    if (!Array)
      return Kind == "PyMethodDef" && method(Init);
    if (Kind.empty() || !Init.getNumInits() || Array->getSize() != Init.getNumInits())
      return false;

    const bool Numbered = Kind == "PyType_Slot" || Kind == "PyModuleDef_Slot" || Kind == "PySlot";
    llvm::SmallDenseSet<unsigned, 16> IDs;
    for (unsigned I = 0; I < Init.getNumInits(); ++I) {
      const auto *Entry = dyn_cast<InitListExpr>(Init.getInit(I)->IgnoreParenImpCasts());
      if (!Entry || Entry->getNumInits() == 0)
        return false;
      if (I + 1 == Init.getNumInits())
        return zero(Entry);
      const auto ID = Numbered ? tableInteger(Entry->getInit(0), Ctx) : std::optional<unsigned>(0);
      if (!ID || (Numbered && (!*ID || !IDs.insert(*ID).second)) || !row(*Entry, Kind, *ID))
        return false;
    }
    return false;
  }
};

bool proveCPythonStaticTable(const VarDecl &Var, llvm::SmallPtrSetImpl<const DeclRefExpr *> &References) {
  const auto *Init = initializedList(Var);
  if (!tableDeclaration(Var) || !Var.hasGlobalStorage() ||
      Var.getTLSKind() != VarDecl::TLS_None || !Init || Var.getType().isVolatileQualified())
    return false;
  llvm::SmallPtrSet<const DeclRefExpr *, 8> Local;
  if (!CPythonTableInitializer(Var.getASTContext(), Local).verify(Var, *Init))
    return false;
  References.insert(Local.begin(), Local.end());
  return true;
}

std::optional<unsigned> methodEntryPosition(const CallExpr &Call) {
  const auto *Fn = Call.getDirectCallee();
  if (!Fn || !Fn->getIdentifier())
    return std::nullopt;
  const StringRef Name = Fn->getName();
  if ((Name == "PyCFunction_New" || Name == "PyCFunction_NewEx" || Name == "PyCMethod_New") &&
      fromCPython(Call, Fn->getASTContext(), "methodobject.h"))
    return 0;
  if ((Name == "PyDescr_NewMethod" || Name == "PyDescr_NewClassMethod") &&
      fromCPython(Call, Fn->getASTContext(), "descrobject.h"))
    return 1;
  return std::nullopt;
}

struct MethodEntry {
  const DeclRefExpr *Table;
  const ArraySubscriptExpr *Subscript;
  const UnaryOperator *Address;
};

std::optional<MethodEntry> indexedMethodEntry(const Expr *E) {
  const auto *Address = addressExpression(E);
  const auto *Entry = Address ? dyn_cast<ArraySubscriptExpr>(
                                    Address->getSubExpr()->IgnoreParenImpCasts())
                              : nullptr;
  if (!Entry)
    return std::nullopt;
  const auto *Ref = dyn_cast<DeclRefExpr>(Entry->getBase()->IgnoreParenImpCasts());
  const auto *Table = Ref ? dyn_cast<VarDecl>(Ref->getDecl()) : nullptr;
  const auto *Index = dyn_cast<IntegerLiteral>(Entry->getIdx()->IgnoreParenImpCasts());
  if (!Table || !tableDeclaration(*Table) || !Index)
    return std::nullopt;
  const auto &Ctx = Table->getASTContext();
  const auto *Array = Ctx.getAsConstantArrayType(Table->getType());
  if (!Array || sdkRecordName(Array->getElementType(), Ctx.getSourceManager()) != "PyMethodDef")
    return std::nullopt;
  const auto Count = Array->getSize().getLimitedValue();
  // The final row is the CPython sentinel and cannot describe a method.
  if (Count <= 1 || Index->getValue().getLimitedValue() >= Count - 1)
    return std::nullopt;
  return MethodEntry{Ref, Entry, Address};
}

class MethodEntryOperands : public RecursiveASTVisitor<MethodEntryOperands> {
  llvm::SmallPtrSetImpl<const Expr *> &Operations;

public:
  explicit MethodEntryOperands(llvm::SmallPtrSetImpl<const Expr *> &Operations)
      : Operations(Operations) {}

  bool TraverseLambdaExpr(LambdaExpr *) { return true; }

  bool VisitCallExpr(CallExpr *E) {
    const auto Position = methodEntryPosition(*E);
    if (!Position || *Position >= E->getNumArgs())
      return true;
    const auto Entry = indexedMethodEntry(E->getArg(*Position));
    if (!Entry)
      return true;
    llvm::SmallPtrSet<const DeclRefExpr *, 8> TableReferences;
    const auto &Table = cast<VarDecl>(*Entry->Table->getDecl());
    if (!proveCPythonStaticTable(Table, TableReferences))
      return true;
    Operations.insert(Entry->Subscript);
    Operations.insert(Entry->Address);
    return true;
  }
};

void collectModuleInitialization(const FunctionDecl &Fn,
                                 llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  if (!Fn.isExternC() || !Fn.getIdentifier() || !Fn.getName().starts_with("PyInit_") ||
      Fn.getNumParams() || !isCPythonPointer(Fn.getReturnType(), Ctx.getSourceManager(), "_object"))
    return;
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Fn.getBody());
  const Expr *Result = Body && Body->size() == 1 ? returnedValue(Body->body_front()) : nullptr;
  const auto *Init = directCall(Result);
  if (!Init || !fromCPython(*Init, Ctx, "moduleobject.h") ||
      Init->getNumArgs() != 1 || Init->getDirectCallee()->getName() != "PyModuleDef_Init")
    return;
  const auto *Address = addressExpression(Init->getArg(0));
  const auto *Table = Address ? directVariable(Address->getSubExpr()) : nullptr;
  llvm::SmallPtrSet<const DeclRefExpr *, 8> References;
  if (!Table || sdkRecordName(Table->getType(), Ctx.getSourceManager()) != "PyModuleDef" ||
      !proveCPythonStaticTable(*Table, References))
    return;
  Operations.insert(Address);
  Operations.insert(Init);
}

const ClassTemplateSpecializationDecl *methodSpan(QualType T, const SourceManager &SM) {
  if (T.isNull()) return nullptr;
  const auto *Span = systemStdType(T.getNonReferenceType(), "span", SM);
  if (!Span || Span->getTemplateArgs().size() != 2)
    return nullptr;
  const TemplateArgument &Element = Span->getTemplateArgs()[0];
  return Element.getKind() == TemplateArgument::Type &&
                 sdkRecordName(Element.getAsType(), SM) == "PyMethodDef"
             ? Span
             : nullptr;
}

const Expr *spanValue(const Expr *E, const SourceManager &SM) {
  for (;;) {
    E = E ? E->IgnoreParenImpCasts() : nullptr;
    if (const auto *Cleanup = dyn_cast_or_null<ExprWithCleanups>(E))
      E = Cleanup->getSubExpr();
    else if (const auto *Temporary = dyn_cast_or_null<MaterializeTemporaryExpr>(E))
      E = Temporary->getSubExpr();
    else if (const auto *Conversion = dyn_cast_or_null<CXXFunctionalCastExpr>(E)) {
      if (!methodSpan(Conversion->getType(), SM) ||
          Conversion->getCastKind() != CK_ConstructorConversion)
        break;
      E = Conversion->getSubExpr();
    } else {
      break;
    }
  }
  return E;
}

const DeclRefExpr *staticMethodProjection(const Expr *E, ASTContext &Ctx) {
  const auto &SM = Ctx.getSourceManager();
  const auto *Projection = directCall(spanValue(E, SM));
  const auto *Fn = Projection ? Projection->getDirectCallee() : nullptr;
  if (!Fn || Fn->getNumParams() != 1 || Projection->getNumArgs() != 1 ||
      !methodSpan(Fn->getReturnType(), SM) || !Fn->hasBody())
    return nullptr;
  const auto *Array = Ctx.getAsConstantArrayType(Fn->getParamDecl(0)->getType().getNonReferenceType());
  if (!Array || Array->getSize().isZero() ||
      sdkRecordName(Array->getElementType(), SM) != "PyMethodDef")
    return nullptr;
  const auto *Table = directVariable(Projection->getArg(0));
  const auto *Body = dyn_cast<CompoundStmt>(Fn->getBody());
  if (!Table || !tableDeclaration(*Table) || !Body || Body->size() != 1)
    return nullptr;
  const Expr *Result = spanValue(returnedValue(Body->body_front()), SM);
  // A libc++ span converting constructor copies the pointer and count.
  if (const auto *Convert = dyn_cast_or_null<CXXConstructExpr>(Result)) {
    if (Convert->getNumArgs() != 1 || !methodSpan(Convert->getType(), SM) ||
        !methodSpan(Convert->getArg(0)->getType(), SM) ||
        !SM.isInSystemHeader(SM.getSpellingLoc(Convert->getConstructor()->getLocation())))
      return nullptr;
    Result = spanValue(Convert->getArg(0), SM);
  }
  const auto *First = dyn_cast_or_null<CXXMemberCallExpr>(Result);
  const auto *Method = First ? First->getMethodDecl() : nullptr;
  const auto *Args = Method ? Method->getTemplateSpecializationArgs() : nullptr;
  if (!Method || !Method->getIdentifier() || Method->getName() != "first" ||
      First->getNumArgs() || !Args || Args->size() != 1 ||
      !SM.isInSystemHeader(SM.getSpellingLoc(Method->getLocation())) ||
      Args->get(0).getKind() != TemplateArgument::Integral ||
      Args->get(0).getAsIntegral().getLimitedValue() + 1 != Array->getSize().getLimitedValue())
    return nullptr;
  const auto *Original = dyn_cast_or_null<CXXConstructExpr>(
      spanValue(First->getImplicitObjectArgument(), SM));
  if (!Original || Original->getNumArgs() != 1 || !methodSpan(Original->getType(), SM) ||
      !SM.isInSystemHeader(SM.getSpellingLoc(Original->getConstructor()->getLocation())) ||
      directVariable(Original->getArg(0)) != Fn->getParamDecl(0))
    return nullptr;
  return sdkSlotReference(Projection->getArg(0));
}

class MethodTableReadCheck : public RecursiveASTVisitor<MethodTableReadCheck> {
  const ParmVarDecl &Param;
  const SourceManager &SM;
  llvm::SmallPtrSetImpl<const ParmVarDecl *> &Active;
  llvm::SmallPtrSet<const VarDecl *, 4> Elements;
  llvm::SmallPtrSet<const DeclRefExpr *, 8> Reads;
  llvm::SmallVector<const DeclRefExpr *, 8> Uses;
  unsigned LambdaDepth = 0;

  void accept(const Expr *E, const VarDecl *Decl) {
    const auto *Ref = sdkSlotReference(E);
    if (Ref && Ref->getDecl() == Decl)
      Reads.insert(Ref);
  }

public:
  MethodTableReadCheck(const ParmVarDecl &Param,
                      llvm::SmallPtrSetImpl<const ParmVarDecl *> &Active)
      : Param(Param), SM(Param.getASTContext().getSourceManager()), Active(Active) {}

  bool TraverseLambdaExpr(LambdaExpr *E) {
    ++LambdaDepth;
    const bool Result = RecursiveASTVisitor::TraverseLambdaExpr(E);
    --LambdaDepth;
    return Result;
  }

  bool VisitCXXForRangeStmt(CXXForRangeStmt *E) {
    const VarDecl *Element = E->getLoopVariable();
    if (!LambdaDepth && directVariable(E->getRangeInit()) == &Param &&
        Element->getType()->isLValueReferenceType() &&
        sdkRecordName(Element->getType().getNonReferenceType(), SM) == "PyMethodDef") {
      Elements.insert(Element);
      accept(E->getRangeInit(), &Param);
    }
    return true;
  }

  bool VisitDeclRefExpr(DeclRefExpr *E) {
    const auto *Var = dyn_cast<VarDecl>(E->getDecl());
    if (Var && (Var == &Param || Elements.contains(Var)))
      Uses.push_back(E);
    return true;
  }

  bool VisitImplicitCastExpr(ImplicitCastExpr *E) {
    const auto *Member = dyn_cast<MemberExpr>(E->getSubExpr()->IgnoreParens());
    const auto *Element = Member ? directVariable(Member->getBase()) : nullptr;
    if (!LambdaDepth && E->getCastKind() == CK_LValueToRValue && Element &&
        Elements.contains(Element) && Member->getMemberDecl()->getName() == "ml_name")
      accept(Member->getBase(), Element);
    return true;
  }

  bool VisitCallExpr(CallExpr *E) {
    const auto *Target = E->getDirectCallee();
    if (LambdaDepth || !Target)
      return true;
    if (const auto *Member = dyn_cast<CXXMemberCallExpr>(E)) {
      const auto *Method = Member->getMethodDecl();
      if (Method && Method->getIdentifier() && Method->getName() == "empty" &&
          !Member->getNumArgs() && Method->isConst() &&
          SM.isInSystemHeader(SM.getSpellingLoc(Method->getLocation())))
        accept(Member->getImplicitObjectArgument(), &Param);
    }
    if (fromCPython(*E, Target->getASTContext(), "")) {
      const StringRef Name = Target->getName();
      const Expr *Argument = Name == "PyCFunction_NewEx" ? E->getArg(0)
                           : Name == "PyDescr_NewMethod" ? E->getArg(1) : nullptr;
      if (const auto *Address = Argument ? addressExpression(Argument) : nullptr) {
        const auto *Element = directVariable(Address->getSubExpr());
        if (Element && Elements.contains(Element))
          accept(Address, Element);
      }
    }
    for (unsigned I = 0; I < E->getNumArgs() && I < Target->getNumParams(); ++I) {
      const Expr *Argument = spanValue(E->getArg(I), SM);
      if (const auto *Copy = dyn_cast_or_null<CXXConstructExpr>(Argument)) {
        if (Copy->getNumArgs() == 1 && methodSpan(Copy->getType(), SM) &&
            Copy->getConstructor()->isCopyConstructor() &&
            SM.isInSystemHeader(SM.getSpellingLoc(Copy->getConstructor()->getLocation())))
          Argument = spanValue(Copy->getArg(0), SM);
      }
      if (Argument && directVariable(Argument) == &Param && verifies(*Target, I, Active))
        accept(Argument, &Param);
    }
    return true;
  }

  static bool verifies(const FunctionDecl &Fn, unsigned Position,
                       llvm::SmallPtrSetImpl<const ParmVarDecl *> &Active) {
    const auto *Def = Fn.getDefinition();
    if (!Def || Position >= Def->getNumParams() || Active.size() == 8)
      return false;
    const ParmVarDecl *Parameter = Def->getParamDecl(Position);
    if (!methodSpan(Parameter->getType(), Fn.getASTContext().getSourceManager()) ||
        !Active.insert(Parameter).second)
      return false;
    MethodTableReadCheck Scan(*Parameter, Active);
    Scan.TraverseStmt(Def->getBody());
    Active.erase(Parameter);
    return llvm::all_of(Scan.Uses, [&](const DeclRefExpr *Use) {
      return Scan.Reads.contains(Use);
    });
  }
};

// These are late checks so forward declarations and slot tables that follow
// their callback definitions cannot become unverified ABI assumptions.
static bool proveScopedObjectLock(const CXXRecordDecl &Record,
                                 llvm::SmallPtrSetImpl<const Expr *> &Operations);

bool declaresConstructorSlot(const FunctionDecl &Fn) {
  return hasMarker(Fn, "safe_cxx.cpython.constructor_slot");
}

bool constructorSlotSignature(const FunctionDecl &Fn) {
  ASTContext &Ctx = Fn.getASTContext();
  const auto *Expected = sdkPrototype(Ctx, "newfunc");
  const auto *Actual = Fn.getType()->getAs<FunctionProtoType>();
  return Fn.getStorageClass() == SC_Static && !isa<CXXMethodDecl>(Fn) &&
         Fn.getTemplatedKind() == FunctionDecl::TK_NonTemplate && Actual && Actual->isNothrow() &&
         matchesSDKCallback(Actual, Expected, Ctx);
}

class ConstructorSlotReturns : public RecursiveASTVisitor<ConstructorSlotReturns> {
  const FunctionDecl &Function;
  llvm::SmallPtrSetImpl<const Expr *> &Transfers;

public:
  ConstructorSlotReturns(const FunctionDecl &Function,
                         llvm::SmallPtrSetImpl<const Expr *> &Transfers)
      : Function(Function), Transfers(Transfers) {}

  bool TraverseLambdaExpr(LambdaExpr *) { return true; }
  bool TraverseDecl(Decl *) { return true; }

  bool VisitReturnStmt(ReturnStmt *Return) {
    const auto *Value = Return->getRetValue();
    if (Value && isNullLiteral(Value))
      return true;
    const auto *Release = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Value));
    const auto *Method = Release ? Release->getMethodDecl() : nullptr;
    const auto *Receiver = Release ? Release->getImplicitObjectArgument() : nullptr;
    const auto *Local = Receiver ? directVariable(Receiver) : nullptr;
    const auto *Record = Local ? Local->getType()->getAsCXXRecordDecl() : nullptr;
    if (!Local || !Local->isLocalVarDecl() || !Local->hasLocalStorage() || !Local->getInit() ||
        Local->getDeclContext() != &Function || !Record || !isProvenOwner(*Record) ||
        !Method || Method->getParent()->getCanonicalDecl() != Record->getCanonicalDecl())
      return false;
    const auto *Field = ownerField(*Record);
    if (!Field || ownerMethod(*Method, Field->getType()) != OwnerMethod::Release)
      return false;
    Transfers.insert(Value);
    Transfers.insert(Release);
    return true;
  }
};

bool proveConstructorSlotReturns(const FunctionDecl &Fn, llvm::SmallPtrSetImpl<const Expr *> &Out) {
  if (!constructorSlotSignature(Fn) || !Fn.hasBody())
    return false;
  llvm::SmallPtrSet<const Expr *, 8> Transfers;
  if (!ConstructorSlotReturns(Fn, Transfers).TraverseStmt(Fn.getBody()) || Transfers.empty())
    return false;
  Out.insert(Transfers.begin(), Transfers.end());
  return true;
}

bool declaresFastcallEntry(const FunctionDecl &Fn) {
  return hasMarker(Fn, "safe_cxx.cpython.fastcall_entry");
}

std::optional<unsigned> fastcallFlags(const FunctionDecl &Fn) {
  ASTContext &Ctx = Fn.getASTContext();
  const auto *Actual = Fn.getType()->getAs<FunctionProtoType>();
  if (!Actual || !Actual->isNothrow() || Fn.isExternallyVisible() || isa<CXXMethodDecl>(Fn))
    return std::nullopt;
  if (matchesSDKCallback(Actual, sdkPrototype(Ctx, "PyCMethod"), Ctx))
    return 0x282;
  if (matchesSDKCallback(Actual, sdkPrototype(Ctx, "PyCFunctionFastWithKeywords"), Ctx) ||
      matchesSDKCallback(Actual, sdkPrototype(Ctx, "_PyCFunctionFastWithKeywords"), Ctx))
    return 0x82;
  return std::nullopt;
}

static const VarDecl *localVariable(const Stmt *Item);
static const VarDecl *localConstant(const Stmt *Item);

const BinaryOperator *fastcallComparison(const Expr *Expression, BinaryOperatorKind Op) {
  const auto *Compare = Expression ? dyn_cast<BinaryOperator>(Expression->IgnoreParenImpCasts()) : nullptr;
  return Compare && Compare->getOpcode() == Op ? Compare : nullptr;
}

const Expr *fastcallFailure(const Stmt *Item, bool Pointer) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Condition = simpleGuardCondition(Guard);
  if (!Condition)
    return nullptr;
  const auto *Block = dyn_cast<CompoundStmt>(Guard->getThen());
  const Stmt *Last = Block && !Block->body_empty() ? Block->body_back() : Guard->getThen();
  const auto *Value = returnedValue(Last);
  if (Pointer)
    return Value && isNullLiteral(Value) ? Condition : nullptr;
  const auto *Minus = Value ? dyn_cast<UnaryOperator>(Value->IgnoreParenImpCasts()) : nullptr;
  return Minus && Minus->getOpcode() == UO_Minus && isInteger(Minus->getSubExpr(), 1)
             ? Condition : nullptr;
}

bool fastcallCastOf(const Expr *Value, const VarDecl &Var, QualType To, const ASTContext &Ctx) {
  const auto *Cast = Value ? dyn_cast<CXXStaticCastExpr>(Value->IgnoreParenImpCasts()) : nullptr;
  return Cast && Ctx.hasSameType(Cast->getType(), To) && directVariable(Cast->getSubExpr()) == &Var;
}

bool checksFastcallCount(const Stmt *Item, const ParmVarDecl &Count,
                         QualType LengthType, const ASTContext &Ctx) {
  const auto *Condition = fastcallFailure(Item, true);
  const auto *Check = Condition ? directCall(negatedOperand(Condition)) : nullptr;
  const auto *Fn = Check ? Check->getDirectCallee() : nullptr;
  const auto *Types = Fn ? Fn->getTemplateSpecializationArgs() : nullptr;
  return Fn && Fn->getIdentifier() && Fn->getName() == "in_range" && Fn->isInStdNamespace() &&
         Ctx.getSourceManager().isInSystemHeader(Fn->getLocation()) && Types && Types->size() == 2 &&
         Types->get(0).getKind() == TemplateArgument::Type && Types->get(1).getKind() == TemplateArgument::Type &&
         Ctx.hasSameType(Types->get(0).getAsType(), LengthType) &&
         Ctx.hasSameUnqualifiedType(Types->get(1).getAsType(), Count.getType()) &&
         Check->getNumArgs() == 1 && directVariable(Check->getArg(0)) == &Count;
}

bool provesFastcallExtent(const CallExpr &Call, QualType LengthType) {
  const auto *Fn = Call.getDirectCallee();
  const auto *Body = Fn ? dyn_cast_or_null<CompoundStmt>(Fn->getBody()) : nullptr;
  if (!Body || Body->size() != 7 || Fn->getNumParams() != 3 || Call.getNumArgs() != 3)
    return false;
  const ASTContext &Ctx = Fn->getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Vector = Fn->getParamDecl(0);
  const auto *Positional = Fn->getParamDecl(1);
  const auto *Keywords = Fn->getParamDecl(2);
  if (!Keywords->getType()->isLValueReferenceType())
    return false;
  const auto *Owner = Keywords->getType()->getPointeeType()->getAsCXXRecordDecl();
  if (!Ctx.hasSameType(Fn->getReturnType(), LengthType) || !LengthType->isSignedIntegerType() ||
      !Ctx.hasSameUnqualifiedType(Positional->getType(), LengthType) ||
      !Ctx.hasSameUnqualifiedType(Vector->getType(), Call.getArg(0)->getType()) ||
      !Owner || !isProvenOwner(*Owner))
    return false;

  auto Items = Body->body_begin();
  const auto *NegativeCount = fastcallComparison(fastcallFailure(Items[0], false), BO_LT);
  if (!NegativeCount || directVariable(NegativeCount->getLHS()) != Positional ||
      !isInteger(NegativeCount->getRHS(), 0))
    return false;

  const auto *Named = localConstant(Items[1]);
  const auto *Select = Named ? dyn_cast<ConditionalOperator>(Named->getInit()->IgnoreParenImpCasts()) : nullptr;
  const auto *NoNames = Select ? fastcallComparison(Select->getCond(), BO_EQ) : nullptr;
  const auto *ReadNames = NoNames ? dyn_cast_or_null<CXXMemberCallExpr>(directCall(NoNames->getLHS())) : nullptr;
  const auto *Read = ReadNames ? ReadNames->getMethodDecl() : nullptr;
  const auto *Field = ownerField(*Owner);
  const auto *NamedSize = Select ? directCall(Select->getFalseExpr()) : nullptr;
  const auto *SizeFn = NamedSize ? NamedSize->getDirectCallee() : nullptr;
  const auto *NegativeNames = fastcallComparison(fastcallFailure(Items[2], false), BO_LT);
  if (!NoNames || !Read || !Field || ownerMethod(*Read, Field->getType()) != OwnerMethod::Get ||
      Read->getParent()->getCanonicalDecl() != Owner->getCanonicalDecl() ||
      directVariable(ReadNames->getImplicitObjectArgument()) != Keywords || !isNullLiteral(NoNames->getRHS()) ||
      !isInteger(Select->getTrueExpr(), 0) || !SizeFn || NamedSize->getNumArgs() != 1 ||
      directVariable(NamedSize->getArg(0)) != Keywords || adapterKind(*SizeFn) != AdapterKind::OwnedTupleSize ||
      !hasProvenCPythonAdapter(*SizeFn) || !Ctx.hasSameType(NamedSize->getType(), LengthType) ||
      !NegativeNames || directVariable(NegativeNames->getLHS()) != Named || !isInteger(NegativeNames->getRHS(), 0))
    return false;

  const auto *Overflow = fastcallComparison(fastcallFailure(Items[3], false), BO_GT);
  const auto *Remaining = Overflow ? fastcallComparison(Overflow->getRHS(), BO_Sub) : nullptr;
  const auto *Max = Remaining ? directCall(Remaining->getLHS()) : nullptr;
  const auto *MaxFn = Max ? dyn_cast_or_null<CXXMethodDecl>(Max->getDirectCallee()) : nullptr;
  const auto *Limits = MaxFn ? dyn_cast<ClassTemplateSpecializationDecl>(MaxFn->getParent()) : nullptr;
  const auto *Size = localConstant(Items[4]);
  const auto *Add = Size ? fastcallComparison(Size->getInit(), BO_Add) : nullptr;
  const auto *Missing = fastcallComparison(fastcallFailure(Items[5], false), BO_LAnd);
  const auto *Nonempty = Missing ? fastcallComparison(Missing->getLHS(), BO_NE) : nullptr;
  const auto *NullVector = Missing ? fastcallComparison(Missing->getRHS(), BO_EQ) : nullptr;
  const auto *Result = returnedValue(Items[6]);
  return Remaining && Limits && Limits->getName() == "numeric_limits" && Limits->isInStdNamespace() &&
         SM.isInSystemHeader(Limits->getLocation()) && Limits->getTemplateArgs().size() == 1 &&
         Limits->getTemplateArgs().get(0).getKind() == TemplateArgument::Type &&
         Ctx.hasSameType(Limits->getTemplateArgs().get(0).getAsType(), LengthType) &&
         MaxFn->isStatic() && MaxFn->getIdentifier() && MaxFn->getName() == "max" && Max->getNumArgs() == 0 &&
         directVariable(Overflow->getLHS()) == Positional && directVariable(Remaining->getRHS()) == Named &&
         Add && directVariable(Add->getLHS()) == Positional && directVariable(Add->getRHS()) == Named &&
         Nonempty && directVariable(Nonempty->getLHS()) == Size && isInteger(Nonempty->getRHS(), 0) &&
         NullVector && directVariable(NullVector->getLHS()) == Vector && isNullLiteral(NullVector->getRHS()) &&
         Result && directVariable(Result) == Size;
}

const CXXConstructExpr *fastcallSpanConstruction(const Expr *Value) {
  Value = Value ? Value->IgnoreParenImpCasts() : nullptr;
  if (const auto *Direct = dyn_cast_or_null<CXXTemporaryObjectExpr>(Value))
    return Direct;
  const auto *Cast = dyn_cast_or_null<CXXFunctionalCastExpr>(Value);
  return Cast && Cast->getCastKind() == CK_ConstructorConversion
             ? dyn_cast<CXXConstructExpr>(Cast->getSubExpr()->IgnoreParenImpCasts()) : nullptr;
}

bool forwardsToFastcallDispatcher(const FunctionDecl &Fn, const CallExpr &Call,
                                  const UnaryOperator *&FunctionAddress) {
  const auto *Template = Fn.getDescribedFunctionTemplate();
  if (!Template)
    Template = Fn.getPrimaryTemplate();
  if (!Template || Template->getTemplateParameters()->size() != 1)
    return false;
  const auto *Parameter = dyn_cast<NonTypeTemplateParmDecl>(Template->getTemplateParameters()->getParam(0));
  if (!Parameter || Parameter->isParameterPack() || !pointedPrototype(Parameter->getType()))
    return false;
  // Preserve the template argument substitution. Stripping implicit casts
  // with IgnoreParenImpCasts also drops that link to the original parameter.
  const Expr *Callee = Call.getCallee();
  for (;;) {
    if (const auto *Parens = dyn_cast<ParenExpr>(Callee))
      Callee = Parens->getSubExpr();
    else if (const auto *Cast = dyn_cast<ImplicitCastExpr>(Callee))
      Callee = Cast->getSubExpr();
    else
      break;
  }
  if (const auto *Ref = dyn_cast<DeclRefExpr>(Callee))
    return Ref->getDecl() == Parameter;
  const auto *Subst = dyn_cast<SubstNonTypeTemplateParmExpr>(Callee);
  if (!Subst || Subst->getParameter() != Parameter)
    return false;
  const auto *Address = addressExpression(Subst->getReplacement()->IgnoreParenImpCasts());
  const auto *Target = Address ? dyn_cast<DeclRefExpr>(Address->getSubExpr()->IgnoreParenImpCasts()) : nullptr;
  if (!Target || !isa<FunctionDecl>(Target->getDecl()))
    return false;
  FunctionAddress = Address;
  return true;
}

bool proveFastcallEntry(const FunctionDecl &Fn, llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto Flags = fastcallFlags(Fn);
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Fn.getBody());
  if (!Flags || !Body || Body->size() != 7)
    return false;
  const auto &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  const unsigned ABIContext = *Flags == 0x282 ? 2 : 1;
  const auto *Vector = Fn.getParamDecl(ABIContext);
  const auto *Positional = Fn.getParamDecl(ABIContext + 1);
  const auto *Keywords = Fn.getParamDecl(ABIContext + 2);
  auto Items = Body->body_begin();
  const auto *Names = localConstant(Items[0]);
  const auto *Retain = Names ? directCall(Names->getInit()->IgnoreImplicit()) : nullptr;
  const auto *RetainFn = Retain ? Retain->getDirectCallee() : nullptr;
  const auto *Length = localConstant(Items[2]);
  const auto *Extent = Length ? directCall(Length->getInit()) : nullptr;
  const auto *Failed = fastcallComparison(fastcallFailure(Items[3], true), BO_LT);
  const auto *Values = localConstant(Items[4]);
  const auto *Choice = Values ? dyn_cast<ConditionalOperator>(Values->getInit()->IgnoreParenImpCasts()) : nullptr;
  const auto *Empty = Choice ? fastcallComparison(Choice->getCond(), BO_EQ) : nullptr;
  const auto *Default = Choice ? fastcallSpanConstruction(Choice->getTrueExpr()) : nullptr;
  const auto *Span = Choice ? fastcallSpanConstruction(Choice->getFalseExpr()) : nullptr;
  const auto *View = Span ? systemStdType(Span->getType(), "span", SM) : nullptr;
  const auto *Result = localVariable(Items[5]);
  const auto *Owner = Result ? Result->getType()->getAsCXXRecordDecl() : nullptr;
  const auto *Dispatch = Result && Result->getInit() ? directCall(Result->getInit()->IgnoreImplicit()) : nullptr;
  const auto *Release = dyn_cast_or_null<CXXMemberCallExpr>(directCall(returnedValue(Items[6])));
  const auto *ReleaseMethod = Release ? Release->getMethodDecl() : nullptr;
  const UnaryOperator *FunctionAddress = nullptr;
  if (!RetainFn || Retain->getNumArgs() != 1 || directVariable(Retain->getArg(0)) != Keywords ||
      adapterKind(*RetainFn) != AdapterKind::RetainRegistrationObject || !hasProvenCPythonAdapter(*RetainFn) ||
      !Extent || Extent->getNumArgs() != 3 || directVariable(Extent->getArg(0)) != Vector ||
      !checksFastcallCount(Items[1], *Positional, Length->getType().getUnqualifiedType(), Ctx) ||
      !fastcallCastOf(Extent->getArg(1), *Positional, Length->getType().getUnqualifiedType(), Ctx) ||
      directVariable(Extent->getArg(2)) != Names ||
      !provesFastcallExtent(*Extent, Length->getType().getUnqualifiedType()) ||
      !Failed || directVariable(Failed->getLHS()) != Length || !isInteger(Failed->getRHS(), 0) ||
      !Empty || directVariable(Empty->getLHS()) != Length || !isInteger(Empty->getRHS(), 0) ||
      !Default || Default->getNumArgs() != 0 || !View || View->getTemplateArgs().size() != 2 ||
      View->getTemplateArgs().get(0).getKind() != TemplateArgument::Type ||
      !Ctx.hasSameType(View->getTemplateArgs().get(0).getAsType(), Vector->getType()->getPointeeType()) ||
      View->getTemplateArgs().get(1).getKind() != TemplateArgument::Integral ||
      !View->getTemplateArgs().get(1).getAsIntegral().isAllOnes() ||
      !Ctx.hasSameType(Default->getType(), Span->getType()) || Span->getNumArgs() != 2 ||
      directVariable(Span->getArg(0)) != Vector || !fastcallCastOf(Span->getArg(1), *Length, Ctx.getSizeType(), Ctx) ||
      !Dispatch || Dispatch->getNumArgs() != ABIContext + 3 || !forwardsToFastcallDispatcher(Fn, *Dispatch, FunctionAddress))
    return false;
  for (unsigned I = 0; I < ABIContext; ++I)
    if (directVariable(Dispatch->getArg(I)) != Fn.getParamDecl(I))
      return false;
  const auto *SpanCopy = dyn_cast<CXXConstructExpr>(Dispatch->getArg(ABIContext)->IgnoreImplicit());
  const Expr *DispatchValues = SpanCopy && SpanCopy->getNumArgs() == 1
                                   ? SpanCopy->getArg(0) : Dispatch->getArg(ABIContext);
  if (directVariable(DispatchValues) != Values ||
      !fastcallCastOf(Dispatch->getArg(ABIContext + 1), *Positional, Length->getType().getUnqualifiedType(), Ctx) ||
      directVariable(Dispatch->getArg(ABIContext + 2)) != Names)
    return false;
  if (!Owner || !isProvenOwner(*Owner) || !ReleaseMethod || Release->getNumArgs() ||
      !Ctx.hasSameType(Dispatch->getType(), Result->getType()) ||
      ReleaseMethod->getParent()->getCanonicalDecl() != Owner->getCanonicalDecl() ||
      ownerMethod(*ReleaseMethod, Release->getType()) != OwnerMethod::Release ||
      directVariable(Release->getImplicitObjectArgument()) != Result)
    return false;
  Operations.insert(Span);
  Operations.insert(Release);
  if (FunctionAddress)
    Operations.insert(FunctionAddress);
  return true;
}

class FastcallEntryUses : public RecursiveASTVisitor<FastcallEntryUses> {
  const SourceManager &SM;
  const llvm::DenseMap<const DeclRefExpr *, const VarDecl *> &Entries;
  const llvm::SmallPtrSetImpl<const VarDecl *> &Registered;
  llvm::SmallVectorImpl<const Decl *> &Invalid;

public:
  FastcallEntryUses(const SourceManager &SM,
                    const llvm::DenseMap<const DeclRefExpr *, const VarDecl *> &Entries,
                    const llvm::SmallPtrSetImpl<const VarDecl *> &Registered,
                    llvm::SmallVectorImpl<const Decl *> &Invalid)
      : SM(SM), Entries(Entries), Registered(Registered), Invalid(Invalid) {}

  bool shouldVisitTemplateInstantiations() const { return true; }

  bool TraverseDecl(Decl *D) {
    if (D && !isa<TranslationUnitDecl>(D) && SM.isInSystemHeader(D->getLocation()))
      return true;
    return RecursiveASTVisitor::TraverseDecl(D);
  }

  bool VisitUnresolvedLookupExpr(UnresolvedLookupExpr *Lookup) {
    for (const NamedDecl *Candidate : Lookup->decls())
      if (const auto *Template = dyn_cast<FunctionTemplateDecl>(Candidate->getUnderlyingDecl());
          Template && declaresFastcallEntry(*Template->getTemplatedDecl()))
        Invalid.push_back(Template->getTemplatedDecl());
    return true;
  }

  bool VisitDeclRefExpr(DeclRefExpr *Reference) {
    const auto *Fn = dyn_cast<FunctionDecl>(Reference->getDecl());
    if (!Fn || !declaresFastcallEntry(*Fn))
      return true;
    const auto It = Entries.find(Reference);
    llvm::SmallPtrSet<const Expr *, 2> Operations;
    if (It == Entries.end() || !Registered.contains(It->second) || !proveFastcallEntry(*Fn, Operations))
      Invalid.push_back(Fn);
    return true;
  }
};

bool declaresFastcallDispatch(const FunctionDecl &Fn) {
  return Fn.getIdentifier() && Fn.getTemplatedKind() == FunctionDecl::TK_NonTemplate &&
         hasMarker(Fn, "safe_cxx.cpython.fastcall_dispatch");
}

static bool declaresOwnedListConversion(const FunctionTemplateDecl &Template) {
  return hasMarker(*Template.getTemplatedDecl(), "safe_cxx.cpython.own_list_element");
}

namespace {
bool usesExactRecordRegion(const FunctionDecl &Accessor);
}

static bool declaresRelativeRecordDestructor(const FunctionDecl &Destroy) {
  const auto *Template = Destroy.getPrimaryTemplate();
  return Template && Template->getIdentifier() && Template->getName() == "destroy_record" &&
         adapterKind(Destroy) == AdapterKind::DeallocEntry;
}

static QualType relativeDestructorRecord(const FunctionDecl &Destroy) {
  const auto *Arguments = Destroy.getTemplateSpecializationArgs();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Destroy.getBody());
  if (!declaresRelativeRecordDestructor(Destroy) || Destroy.isExternallyVisible() ||
      Destroy.getNumParams() != 1 ||
      !Arguments || !Arguments->size() || (*Arguments)[0].getKind() != TemplateArgument::Type ||
      !Body || Body->size() != 7)
    return {};
  const auto *Local = localVariable(Body->body_begin()[2]);
  const auto *Region = Local ? directCall(Local->getInit()) : nullptr;
  const auto *Accessor = Region ? Region->getDirectCallee() : nullptr;
  if (!Accessor || Accessor->isExternallyVisible() || Region->getNumArgs() != 1 ||
      directVariable(Region->getArg(0)) != Destroy.getParamDecl(0) ||
      !Region->getType()->isPointerType() || !usesExactRecordRegion(*Accessor))
    return {};
  const auto &Ctx = Destroy.getASTContext();
  const auto Layout = Region->getType()->getPointeeType();
  const auto *Record = dyn_cast_or_null<ClassTemplateSpecializationDecl>(Layout->getAsCXXRecordDecl());
  if (!Record || !Record->getDefinition() || !Record->isStandardLayout())
    return {};
  const auto &Types = Record->getTemplateArgs();
  return Types.size() && Types[0].getKind() == TemplateArgument::Type &&
                 Ctx.hasSameType(Types[0].getAsType(), (*Arguments)[0].getAsType())
             ? Layout : QualType();
}

// An absent result belongs to a different registration mechanism. An empty
// QualType means a relative record was found but its storage is unverified.
static std::optional<QualType> verifiesRelativeRecordSpec(const VarDecl &Spec, const DeclRefExpr &Slots) {
  const auto *Table = dyn_cast<VarDecl>(Slots.getDecl());
  const auto *Entries = Table ? initializedList(*Table) : nullptr;
  if (!Entries)
    return std::nullopt;
  const auto &Ctx = Spec.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  QualType Layout;
  unsigned Deallocators = 0;
  bool RecordDestructor = false;
  bool DefaultAllocation = true;
  for (const Expr *Item : Entries->inits()) {
    const auto *Entry = dyn_cast<InitListExpr>(Item->IgnoreParenImpCasts());
    if (!Entry || Entry->getNumInits() != 2)
      continue;
    const auto *ID = Entry->getInit(0);
    // Relative storage uses the default allocator and an implicit object base.
    if (exactSlotID(ID, 47, SM) || exactSlotID(ID, 48, SM) || exactSlotID(ID, 49, SM) ||
        exactSlotID(ID, 74, SM))
      DefaultAllocation = false;
    if (!exactSlotID(ID, 52, SM))
      continue;
    ++Deallocators;
    const auto *Ref = sdkSlotReference(Entry->getInit(1));
    const auto *Target = Ref ? dyn_cast<FunctionDecl>(Ref->getDecl()) : nullptr;
    if (Target && declaresRelativeRecordDestructor(*Target)) {
      RecordDestructor = true;
      if (const auto Record = relativeDestructorRecord(*Target); !Record.isNull())
        Layout = Record;
    }
  }
  const auto *Init = initializedList(Spec);
  const auto Extent = Init && Init->getNumInits() == 5
                          ? Init->getInit(1)->getIntegerConstantExpr(Ctx) : std::nullopt;
  if (Layout.isNull()) {
    if (RecordDestructor && Extent && Extent->isNegative())
      return QualType();
    return std::nullopt;
  }
  if (!Init || Init->getNumInits() != 5 || Deallocators != 1 || !DefaultAllocation ||
      !Ctx.hasSameType(Init->getInit(1)->getType(), Ctx.IntTy) ||
      Ctx.getTypeAlign(Layout) > Ctx.getTypeAlign(Ctx.VoidPtrTy))
    return QualType();
  const auto *Minus = dyn_cast<UnaryOperator>(Init->getInit(1)->IgnoreParenImpCasts());
  const auto Flags = Init->getInit(3)->getIntegerConstantExpr(Ctx);
  constexpr unsigned BaseTypeFlag = 1u << 10;
  return Minus && Minus->getOpcode() == UO_Minus && Extent && Extent->isNegative() &&
         exactSizeOf(Minus->getSubExpr(), Layout, Ctx) &&
         -Extent->getSExtValue() == Ctx.getTypeSizeInChars(Layout).getQuantity() &&
         isInteger(Init->getInit(2), 0) && Flags && (Flags->getLimitedValue() & BaseTypeFlag) == 0
             ? Layout : QualType();
}

namespace {
bool verifyDispatchClaims(const FunctionDecl &Function);
bool verifyOwnedListConversion(const FunctionDecl &Function);
}

struct RelativeRecordRegistration {
  const VarDecl *Slots;
  const DeclRefExpr *Use;
  const CXXRecordDecl *Layout;
};

class CPythonRegistrationCheck : public RecursiveASTVisitor<CPythonRegistrationCheck> {
  const SourceManager &SM;
  llvm::SmallPtrSet<const DeclRefExpr *, 8> SlotReferences;
  llvm::SmallVector<const DeclRefExpr *, 8> EntryReferences;
  llvm::SmallVector<const FunctionDecl *, 8> ModuleExports;
  llvm::SmallVector<const FunctionDecl *, 4> StateAccessors;
  llvm::SmallPtrSet<const Expr *, 32> ForwardedVisits;
  llvm::SmallPtrSet<const DeclRefExpr *, 8> RegisteredTraversals;
  llvm::SmallVector<const DeclRefExpr *, 8> GCReferences;
  llvm::SmallVector<const CallExpr *, 8> GCCalls;
  llvm::SmallVector<const MemberExpr *, 8> GCMemberReferences;
  llvm::SmallPtrSet<const DeclRefExpr *, 32> TableConsumers;
  llvm::SmallVector<const DeclRefExpr *, 32> TableReferences;
  llvm::SmallVector<const VarDecl *, 16> Tables;
  llvm::SmallVector<const CXXRecordDecl *, 4> ThreadDetachScopes;
  llvm::SmallVector<const CXXRecordDecl *, 4> ObjectLockScopes;
  llvm::SmallVector<const CXXRecordDecl *, 4> BufferOwners;
  llvm::DenseMap<const VarDecl *, const DeclRefExpr *> SpecSlots;
  llvm::DenseMap<const DeclRefExpr *, const CallExpr *> SpecFactoryUses;
  llvm::SmallPtrSet<const DeclRefExpr *, 16> SpecConstructorUses;
  llvm::SmallVector<const DeclRefExpr *, 16> LocalUses;
  llvm::SmallVector<const FunctionDecl *, 8> Constructors;
  llvm::SmallVector<const FunctionDecl *, 8> FastcallDispatches;
  llvm::SmallVector<const FunctionDecl *, 8> OwnedListConversions;
  llvm::SmallVector<const DeclRefExpr *, 8> ConstructorUses;
  llvm::DenseMap<const DeclRefExpr *, const VarDecl *> ConstructorSlots;
  llvm::DenseMap<const DeclRefExpr *, const VarDecl *> FastcallEntries;
  bool HasRecordAccessor = false;

  void acceptSDKTableArgument(const Expr *E, StringRef Kind) {
    const auto *Ref = sdkSlotReference(E);
    const auto *Var = Ref ? dyn_cast<VarDecl>(Ref->getDecl()) : nullptr;
    if (!Var)
      return;
    QualType Type = Var->getType();
    if (const auto *Array = Var->getASTContext().getAsArrayType(Type))
      Type = Array->getElementType();
    if (sdkRecordName(Type, SM) == Kind)
      TableConsumers.insert(Ref);
  }

public:
  explicit CPythonRegistrationCheck(const SourceManager &SM) : SM(SM) {}

  bool TraverseDecl(Decl *D) {
    if (D && !isa<TranslationUnitDecl>(D) && SM.isInSystemHeader(D->getLocation()))
      return true;
    return RecursiveASTVisitor::TraverseDecl(D);
  }

  bool VisitFunctionDecl(FunctionDecl *FD) {
    if (!FD->doesThisDeclarationHaveABody() || !FD->getIdentifier())
      return true;
    if (adapterKind(*FD) == AdapterKind::ModuleState)
      StateAccessors.push_back(FD);
    if (declaresConstructorSlot(*FD))
      Constructors.push_back(FD);
    if (declaresFastcallDispatch(*FD))
      FastcallDispatches.push_back(FD);
    if (hasMarker(*FD, "safe_cxx.cpython.gc_traverse"))
      collectGCOperations(*FD, ForwardedVisits);
    if (FD->isExternC() && FD->getName().starts_with("PyModExport_")) {
      ModuleExports.push_back(FD);
      const auto *Body = dyn_cast<CompoundStmt>(FD->getBody());
      const Expr *Result = Body && !Body->body_empty() ? returnedValue(Body->body_back()) : nullptr;
      if (Result)
        acceptSDKTableArgument(Result, "PySlot");
    }
    return true;
  }

  bool hasRecordAccessor() const { return HasRecordAccessor; }

  bool VisitFunctionTemplateDecl(FunctionTemplateDecl *Template) {
    if (Template->getIdentifier() && Template->getName() == "record_data")
      HasRecordAccessor = true;
    if (!declaresOwnedListConversion(*Template) ||
        !Template->getTemplatedDecl()->doesThisDeclarationHaveABody())
      return true;
    for (const FunctionDecl *Fn : Template->specializations()) {
      if (Fn->getTemplateSpecializationKind() != TSK_ImplicitInstantiation)
        continue;
      if (const auto *Definition = Fn->getDefinition())
        OwnedListConversions.push_back(Definition);
    }
    return true;
  }

  bool VisitCXXRecordDecl(CXXRecordDecl *Record) {
    if (Record->isThisDeclarationADefinition() &&
        (hasMarker(*Record, "safe_cxx.cpython.thread_detach_scope") ||
         hasMarker(*Record, "safe_cxx.cpython.thread_attach_scope")))
      ThreadDetachScopes.push_back(Record);
    if (Record->isThisDeclarationADefinition() &&
        hasMarker(*Record, "safe_cxx.cpython.object_lock_scope"))
      ObjectLockScopes.push_back(Record);
    if (Record->isThisDeclarationADefinition() && declaresBufferExport(*Record))
      BufferOwners.push_back(Record);
    return true;
  }

  bool VisitVarDecl(VarDecl *Var) {
    if (tableDeclaration(*Var))
      Tables.push_back(Var);
    const auto *Array = Var->getASTContext().getAsConstantArrayType(Var->getType());
    if (Array && tableDeclaration(*Var) && sdkRecordName(Array->getElementType(), SM) == "PyType_Slot")
      if (const auto *Init = initializedList(*Var))
        for (const Expr *Value : Init->inits()) {
          const auto *Slot = dyn_cast<InitListExpr>(Value->IgnoreParenImpCasts());
          if (!Slot || Slot->getNumInits() != 2 || !exactSlotID(Slot->getInit(0), 65, SM))
            continue;
          const auto *Ref = sdkSlotReference(Slot->getInit(1));
          const auto *Fn = Ref ? dyn_cast<FunctionDecl>(Ref->getDecl()) : nullptr;
          if (Fn && declaresConstructorSlot(*Fn))
            ConstructorSlots.try_emplace(Ref, Var->getCanonicalDecl());
        }
    if (Array && tableDeclaration(*Var) && sdkRecordName(Array->getElementType(), SM) == "PyMethodDef")
      if (const auto *Init = initializedList(*Var))
        for (const Expr *Value : Init->inits()) {
          const auto *Entry = dyn_cast<InitListExpr>(Value->IgnoreParenImpCasts());
          if (!Entry || Entry->getNumInits() != 4)
            continue;
          const auto *Operand = sdkOpaqueOperand(Entry->getInit(1));
          const auto *Ref = Operand ? dyn_cast<DeclRefExpr>(Operand) : nullptr;
          const auto *Fn = Ref ? dyn_cast<FunctionDecl>(Ref->getDecl()) : nullptr;
          if (!Fn || !declaresFastcallEntry(*Fn))
            continue;
          const auto Flags = tableInteger(Entry->getInit(2), Var->getASTContext());
          const auto Expected = fastcallFlags(*Fn);
          if (Flags && Expected && (*Flags & ~0x70u) == *Expected)
            FastcallEntries.try_emplace(Ref, Var->getCanonicalDecl());
        }
    if (!Var->isLocalVarDecl() || Var->hasGlobalStorage() ||
        sdkRecordName(Var->getType(), SM) != "PyType_Spec")
      return true;
    const auto *Init = initializedList(*Var);
    if (!Init || Init->getNumInits() != 5)
      return true;
    const auto *Ref = sdkSlotReference(Init->getInit(4));
    const auto *Slot = Ref ? dyn_cast<VarDecl>(Ref->getDecl()) : nullptr;
    if (Slot && hasMarker(*Slot, "safe_cxx.cpython.static_table") &&
        membersFitTypeSpec(*Init->getInit(1), *Init->getInit(4), Var->getASTContext()))
      SpecSlots.try_emplace(Var->getCanonicalDecl(), Ref);
    return true;
  }

  bool VisitInitListExpr(InitListExpr *E) {
    if (InitListExpr *Semantic = E->getSemanticForm())
      E = Semantic;
    const StringRef Kind = sdkRecordName(E->getType(), SM);
    const Expr *Traverse = nullptr;
    if (Kind == "PyType_Slot" && E->getNumInits() == 2 &&
        exactSlotID(E->getInit(0), 71, SM)) {
      Traverse = E->getInit(1);
    } else if (Kind == "PyModuleDef" && E->getNumInits() == 9) {
      Traverse = E->getInit(6);
    } else if (Kind == "PySlot" && E->getNumInits() == 4 &&
               exactSlotID(E->getInit(0), 104, SM)) {
      const auto *Union = dyn_cast<InitListExpr>(E->getInit(3)->IgnoreParenImpCasts());
      if (Union && Union->getNumInits() == 1 && Union->getInitializedFieldInUnion() &&
          Union->getInitializedFieldInUnion()->getName() == "sl_func")
        Traverse = Union->getInit(0);
    }
    if (const auto *Ref = sdkSlotReference(Traverse))
      if (const auto *FD = dyn_cast<FunctionDecl>(Ref->getDecl());
          FD && FD->getNumParams() == 3 && gcParameters(*FD))
        RegisteredTraversals.insert(Ref);

    const auto *Record = E->getType()->getAsRecordDecl();
    const auto *Alias = Record ? Record->getTypedefNameForAnonDecl() : nullptr;
    if (!Alias || Alias->getName() != "PyType_Slot" ||
        !inCPythonHeaders(SM, Alias->getLocation(), "object.h") ||
        E->getNumInits() != 2 || !exactSlotID(E->getInit(0), 52, SM))
      return true;
    const auto *Cast = dyn_cast<CXXReinterpretCastExpr>(E->getInit(1)->IgnoreParenImpCasts());
    const auto *Ref = Cast ? dyn_cast<DeclRefExpr>(Cast->getSubExpr()->IgnoreParenImpCasts()) : nullptr;
    if (Ref)
      SlotReferences.insert(Ref);
    return true;
  }

  bool VisitDeclRefExpr(DeclRefExpr *E) {
    const auto *FD = dyn_cast<FunctionDecl>(E->getDecl());
    if (FD && adapterKind(*FD) == AdapterKind::DeallocEntry)
      EntryReferences.push_back(E);
    if (FD && declaresConstructorSlot(*FD))
      ConstructorUses.push_back(E);
    if (FD && gcParameters(*FD))
      GCReferences.push_back(E);
    if (const auto *Var = dyn_cast<VarDecl>(E->getDecl())) {
      if (tableDeclaration(*Var))
        TableReferences.push_back(E);
      if (Var->isLocalVarDecl() && sdkRecordName(Var->getType(), SM) == "PyType_Spec")
        LocalUses.push_back(E);
    }
    return true;
  }

  bool VisitBinaryOperator(BinaryOperator *E) {
    if (!E->isEqualityOp())
      return true;
    const auto *GetDef = directCall(E->getLHS());
    const auto *Callee = GetDef ? GetDef->getDirectCallee() : nullptr;
    if (Callee && fromCPython(*GetDef, Callee->getASTContext(), "moduleobject.h") &&
        Callee->getName() == "PyModule_GetDef")
      acceptSDKTableArgument(E->getRHS(), "PyModuleDef");
    return true;
  }

  bool VisitCallExpr(CallExpr *E) {
    const auto *FD = E->getDirectCallee();
    if (!FD)
      return true;
    if (gcParameters(*FD))
      GCCalls.push_back(E);
    for (unsigned I = 0; I < E->getNumArgs() && I < FD->getNumParams(); ++I) {
      if (methodSpan(FD->getParamDecl(I)->getType(), SM)) {
        if (const auto *Projection =
                staticMethodProjection(E->getArg(I), FD->getASTContext())) {
          llvm::SmallPtrSet<const ParmVarDecl *, 8> Active;
          if (MethodTableReadCheck::verifies(*FD, I, Active))
            TableConsumers.insert(Projection);
        }
      }
      if (!matchesTypeSpec(*FD->getParamDecl(I))) continue;
      const auto *Ref = typeSpecValueReference(E->getArg(I));
      const auto *Spec = Ref ? dyn_cast<VarDecl>(Ref->getDecl()) : nullptr;
      llvm::SmallPtrSet<const ParmVarDecl *, 8> Active;
      if (Spec && matchesTypeSpec(*Spec) && TypeSpecConsumerCheck::verifies(*FD, I, Active)) {
        TableConsumers.insert(Ref);
        SpecConstructorUses.insert(Ref);
      }
    }
    if (!fromCPython(*E, FD->getASTContext(), ""))
      return true;
    const StringRef Name = FD->getName();
    if (Name == "PyModuleDef_Init")
      acceptSDKTableArgument(E->getArg(0), "PyModuleDef");
    if (Name == "PyType_GetModuleByDef" || Name == "PyType_GetModuleByToken")
      acceptSDKTableArgument(E->getArg(1), "PyModuleDef");
    if (const auto Position = methodEntryPosition(*E); Position && *Position < E->getNumArgs()) {
      const auto *Argument = E->getArg(*Position);
      acceptSDKTableArgument(Argument, "PyMethodDef");
      if (const auto Entry = indexedMethodEntry(Argument))
        TableConsumers.insert(Entry->Table);
    }

    if (const auto Position = typeSpecAPIPosition(*E)) {
      const auto *Address = addressExpression(E->getArg(*Position));
      if (const auto *Ref = Address ? sdkSlotReference(Address) : nullptr) {
        SpecConstructorUses.insert(Ref);
        SpecFactoryUses.try_emplace(Ref, E);
        TableConsumers.insert(Ref);
      }
    }
    return true;
  }

  bool VisitMemberExpr(MemberExpr *E) {
    if (const auto *FD = dyn_cast<FunctionDecl>(E->getMemberDecl()); FD && gcParameters(*FD))
      GCMemberReferences.push_back(E);
    return true;
  }

  void check(const ASTContext &Ctx, llvm::SmallVectorImpl<const Decl *> &Invalid,
             llvm::SmallVectorImpl<RelativeRecordRegistration> &RelativeRecords) const {
    for (const FunctionDecl *Fn : FastcallDispatches)
      if (!verifyDispatchClaims(*Fn))
        Invalid.push_back(Fn);
    for (const FunctionDecl *Fn : OwnedListConversions)
      if (!verifyOwnedListConversion(*Fn))
        Invalid.push_back(Fn);
    for (const CXXRecordDecl *Record : BufferOwners)
      if (!hasProvenBufferExport(*Record))
        Invalid.push_back(Record);
    for (const CXXRecordDecl *Record : ThreadDetachScopes)
      if (!scopedThreadOperation(*Record, hasMarker(*Record, "safe_cxx.cpython.thread_attach_scope")))
        Invalid.push_back(Record);
    for (const CXXRecordDecl *Record : ObjectLockScopes) {
      llvm::SmallPtrSet<const Expr *, 8> Operations;
      if (!proveScopedObjectLock(*Record, Operations))
        Invalid.push_back(Record);
    }
    for (const DeclRefExpr *Ref : EntryReferences)
      if (!SlotReferences.contains(Ref))
        Invalid.push_back(Ref->getDecl());
    llvm::SmallPtrSet<const Expr *, 16> CallsWithinTraversal;
    for (const CallExpr *Call : GCCalls) {
      if (ForwardedVisits.contains(Call))
        CallsWithinTraversal.insert(Call->getCallee()->IgnoreParenImpCasts());
      else
        Invalid.push_back(Call->getDirectCallee());
    }
    for (const DeclRefExpr *Ref : GCReferences)
      if (!CallsWithinTraversal.contains(Ref) && !RegisteredTraversals.contains(Ref))
        Invalid.push_back(Ref->getDecl());
    for (const MemberExpr *Ref : GCMemberReferences)
      if (!CallsWithinTraversal.contains(Ref))
        Invalid.push_back(Ref->getMemberDecl());
    llvm::SmallPtrSet<const DeclRefExpr *, 32> Allowed(TableConsumers.begin(), TableConsumers.end());
    llvm::SmallPtrSet<const VarDecl *, 16> Checked;
    for (const VarDecl *Table : Tables) {
      if (Checked.insert(Table->getCanonicalDecl()).second &&
          !proveCPythonStaticTable(*Table, Allowed))
        Invalid.push_back(Table);
    }
    llvm::SmallPtrSet<const VarDecl *, 8> EscapedSpecs;
    llvm::SmallPtrSet<const VarDecl *, 8> ClosedFactories;
    llvm::SmallPtrSet<const VarDecl *, 8> OtherFactories;
    for (const DeclRefExpr *Use : LocalUses) {
      const auto *Spec = cast<VarDecl>(Use->getDecl())->getCanonicalDecl();
      if (!SpecConstructorUses.contains(Use))
        EscapedSpecs.insert(Spec);
      const auto *Call = SpecFactoryUses.lookup(Use);
      if (!Call) {
        OtherFactories.insert(Spec);
        continue;
      }
      const auto Position = typeSpecAPIPosition(*Call);
      if (Call->getDirectCallee()->getName() == "PyType_FromSpec" ||
          (Position && *Position + 1 < Call->getNumArgs() && isNullLiteral(Call->getArg(*Position + 1))))
        ClosedFactories.insert(Spec);
      else
        OtherFactories.insert(Spec);
    }
    for (const auto &[Spec, SlotUse] : SpecSlots) {
      if (!EscapedSpecs.contains(Spec))
        Allowed.insert(SlotUse);
      if (const auto Layout = verifiesRelativeRecordSpec(*Spec, *SlotUse)) {
        if (Layout->isNull() || EscapedSpecs.contains(Spec) || !ClosedFactories.contains(Spec) ||
            OtherFactories.contains(Spec))
          Invalid.push_back(Spec);
        else
          RelativeRecords.push_back({cast<VarDecl>(SlotUse->getDecl()), SlotUse,
                                     (*Layout)->getAsCXXRecordDecl()->getCanonicalDecl()});
      }
    }
    llvm::SmallPtrSet<const VarDecl *, 8> UsedTables;
    for (const DeclRefExpr *Ref : TableReferences)
      if (Allowed.contains(Ref))
        UsedTables.insert(cast<VarDecl>(Ref->getDecl())->getCanonicalDecl());
      else
        Invalid.push_back(Ref->getDecl());
    FastcallEntryUses(SM, FastcallEntries, UsedTables, Invalid).TraverseDecl(Ctx.getTranslationUnitDecl());
    llvm::SmallPtrSet<const FunctionDecl *, 8> RegisteredConstructors;
    for (const DeclRefExpr *Ref : ConstructorUses) {
      const auto Slot = ConstructorSlots.find(Ref);
      if (Slot == ConstructorSlots.end() || !UsedTables.contains(Slot->second))
        Invalid.push_back(Ref->getDecl());
      else
        RegisteredConstructors.insert(cast<FunctionDecl>(Ref->getDecl())->getCanonicalDecl());
    }
    for (const auto *Fn : Constructors) {
      llvm::SmallPtrSet<const Expr *, 8> Transfers;
      if (!RegisteredConstructors.contains(Fn->getCanonicalDecl()) ||
          !proveConstructorSlotReturns(*Fn, Transfers))
        Invalid.push_back(Fn);
    }

    for (const FunctionDecl *Fn : StateAccessors) {
      const auto *Body = dyn_cast<CompoundStmt>(Fn->getBody());
      llvm::SmallPtrSet<const Expr *, 8> Operations;
      const auto Layout = Body ? proveModuleStateAdapter(*Fn, *Body, Operations) : std::nullopt;
      if (!Layout)
        continue; // Already rejected by the ordinary function checks.
      if (!Layout->Token) {
        const auto *Def = initializedList(*Layout->Identity);
        if (!Def || Def->getNumInits() != 9 ||
            !exactSizeOf(Def->getInit(3), Layout->State, Fn->getASTContext()))
          Invalid.push_back(Fn);
        continue;
      }
      // A token has meaning only together with the size in its export table.
      unsigned Matches = 0;
      bool Inconsistent = false;
      for (const FunctionDecl *Export : ModuleExports) {
        const auto *ExportBody = dyn_cast<CompoundStmt>(Export->getBody());
        if (!ExportBody || ExportBody->body_empty())
          continue;
        const Expr *Result = returnedValue(ExportBody->body_back());
        const auto *Table = Result ? directVariable(Result) : nullptr;
        const auto *Init = Table && Table->isStaticLocal() ? initializedList(*Table) : nullptr;
        if (const auto Match = Init ? matchModuleSlots(*Init, *Layout) : std::nullopt) {
          ++Matches;
          Inconsistent |= !*Match;
        }
      }
      if (Matches != 1 || Inconsistent)
        Invalid.push_back(Fn);
    }
  }
};

static const DeclRefExpr *builtinException(const Expr *Input, const ASTContext &Ctx);

static const CallExpr *errorIndicatorType(const Expr *Input, const ASTContext &Ctx) {
  const auto *Call = directCall(Input);
  return Call && fromCPython(*Call, Ctx, "pyerrors.h") &&
                 Call->getDirectCallee()->getName() == "PyErr_Occurred" &&
                 Call->getNumArgs() == 0 &&
                 isCPythonPointer(Call->getType(), Ctx.getSourceManager(), "_object")
             ? Call
             : nullptr;
}

static bool proveErrorMatch(const CompoundStmt &Body, const ASTContext &Ctx,
                            llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Guard = dyn_cast<IfStmt>(*(Body.body_begin() + 1));
  if (!Guard || Guard->getInit() || Guard->getConditionVariable() ||
      Guard->getElse() || Guard->isConstexpr() || Guard->isConsteval())
    return false;
  const auto *Empty =
      dyn_cast<BinaryOperator>(Guard->getCond()->IgnoreParenImpCasts());
  const auto *ReturnFalse =
      dyn_cast_or_null<CXXBoolLiteralExpr>(returnedValue(Guard->getThen()));
  if (!Empty || Empty->getOpcode() != BO_EQ || !isNullLiteral(Empty->getRHS()) ||
      !ReturnFalse || ReturnFalse->getValue())
    return false;
  const auto *Error = errorIndicatorType(Empty->getLHS(), Ctx);
  const auto *Result = dyn_cast_or_null<BinaryOperator>(returnedValue(Body.body_back()));
  if (!Error || !Result || Result->getOpcode() != BO_NE ||
      !isInteger(Result->getRHS(), 0))
    return false;
  const auto *Match = directCall(Result->getLHS());
  if (!Match || !fromCPython(*Match, Ctx, "pyerrors.h") ||
      Match->getDirectCallee()->getName() != "PyErr_ExceptionMatches" ||
      Match->getNumArgs() != 1 || !Ctx.hasSameType(Match->getType(), Ctx.IntTy))
    return false;
  const auto *Exception = builtinException(Match->getArg(0), Ctx);
  if (!Exception)
    return false;

  // A match requires a pending exception. The early return proves it is set
  // on the remaining path, and loading the SDK exception class runs no code.
  Operations.insert(Error);
  Operations.insert(Match);
  Operations.insert(Exception);
  return true;
}

static bool proveErrorIndicator(const FunctionDecl &Fn, const CompoundStmt &Body,
                                llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  if (Fn.getNumParams() || (Body.size() != 2 && Body.size() != 3))
    return false;
  const ASTContext &Ctx = Fn.getASTContext();
  const auto *Attached = attachmentCheck(Body.body_front(), Ctx);
  if (!Attached)
    return false;

  const QualType Result = Fn.getReturnType();
  const Stmt *Action = *(Body.body_begin() + 1);
  const CallExpr *Call = nullptr;
  if (Body.size() == 3 && Result->isBooleanType()) {
    if (!proveErrorMatch(Body, Ctx, Operations))
      return false;
    Operations.insert(Attached);
    return true;
  }
  if (Body.size() == 2 && Result->isBooleanType()) {
    // The error type is borrowed from the thread state. It may only be
    // compared to null here because clearing the indicator can invalidate it.
    const auto *Check = dyn_cast_or_null<BinaryOperator>(returnedValue(Action));
    if (!Check || Check->getOpcode() != BO_NE || !isNullLiteral(Check->getRHS()))
      return false;
    Call = errorIndicatorType(Check->getLHS(), Ctx);
    if (!Call)
      return false;
  } else if (Body.size() == 2 && Result->isVoidType()) {
    Call = directCall(Action);
    if (!Call || !fromCPython(*Call, Ctx, "pyerrors.h") ||
        Call->getDirectCallee()->getName() != "PyErr_Clear" ||
        Call->getNumArgs() || !Call->getType()->isVoidType())
      return false;
  } else if (Body.size() == 3 &&
             isCPythonPointer(Result, Ctx.getSourceManager(), "_object")) {
    // CPython always returns null here. Discard its result and return the
    // sentinel explicitly so this adapter cannot introduce a strong claim.
    const auto *Discard = dyn_cast<CStyleCastExpr>(Action);
    if (!Discard || Discard->getCastKind() != CK_ToVoid ||
        !isNullLiteral(returnedValue(Body.body_back())))
      return false;
    Call = directCall(Discard->getSubExpr());
    if (!Call || !fromCPython(*Call, Ctx, "pyerrors.h") ||
        Call->getDirectCallee()->getName() != "PyErr_NoMemory" ||
        Call->getNumArgs() ||
        !isCPythonPointer(Call->getType(), Ctx.getSourceManager(), "_object"))
      return false;
  } else {
    return false;
  }
  Operations.insert(Attached);
  Operations.insert(Call);
  return true;
}

static const DeclRefExpr *builtinException(const Expr *Input, const ASTContext &Ctx) {
  const auto *Reference = dyn_cast<DeclRefExpr>(Input->IgnoreParenImpCasts());
  const auto *Exception = Reference ? dyn_cast<VarDecl>(Reference->getDecl()) : nullptr;
  const SourceManager &SM = Ctx.getSourceManager();
  if (!Exception || !Exception->getIdentifier() || !Exception->hasExternalStorage() ||
      !isCPythonPointer(Exception->getType(), SM, "_object"))
    return nullptr;
  const StringRef Name = Exception->getName();
  if (Name != "PyExc_AttributeError" && Name != "PyExc_BufferError" &&
      Name != "PyExc_ImportError" && Name != "PyExc_IndexError" &&
      Name != "PyExc_KeyError" && Name != "PyExc_MemoryError" &&
      Name != "PyExc_ReferenceError" && Name != "PyExc_UnicodeEncodeError" &&
      Name != "PyExc_NotImplementedError" && Name != "PyExc_OSError" &&
      Name != "PyExc_OverflowError" &&
      Name != "PyExc_RuntimeError" && Name != "PyExc_SystemError" &&
      Name != "PyExc_TypeError" && Name != "PyExc_ValueError")
    return nullptr;
  return llvm::all_of(Exception->redecls(), [&](const VarDecl *Decl) {
    return inCPythonHeaders(SM, Decl->getLocation(), "pyerrors.h");
  }) ? Reference : nullptr;
}

static bool isStandardCharTraits(QualType Type, const ASTContext &Ctx, QualType Char = {}) {
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Traits = dyn_cast_or_null<ClassTemplateSpecializationDecl>(Type->getAsCXXRecordDecl());
  return Traits && Traits->getIdentifier() && Traits->getName() == "char_traits" &&
         Traits->isInStdNamespace() && SM.isInSystemHeader(SM.getSpellingLoc(Traits->getLocation())) &&
         Traits->getTemplateArgs().size() == 1 &&
         Traits->getTemplateArgs()[0].getKind() == TemplateArgument::Type &&
         Ctx.hasSameType(Traits->getTemplateArgs()[0].getAsType(), Char.isNull() ? Ctx.CharTy : Char);
}

static const CXXMemberCallExpr *checkedCString(const Expr *Expression, const VarDecl *Variable,
                                              const ASTContext &Ctx) {
  const SourceManager &SM = Ctx.getSourceManager();
  QualType Type = Variable->getType();
  if (const auto *Reference = Type->getAs<LValueReferenceType>())
    Type = Reference->getPointeeType();
  else if (isa<ParmVarDecl>(Variable) || !Variable->hasLocalStorage())
    return nullptr;
  if (!Type.isConstQualified() || Type.isVolatileQualified())
    return nullptr;
  const auto *String = systemStdType(Type, "basic_string", SM);
  if (!String)
    return nullptr;
  const TemplateArgumentList &Args = String->getTemplateArgs();
  if (Args.size() != 3 || !llvm::all_of(Args.asArray(), [](const TemplateArgument &Arg) {
        return Arg.getKind() == TemplateArgument::Type;
      }) || !Ctx.hasSameType(Args[0].getAsType(), Ctx.CharTy))
    return nullptr;
  const auto *Allocator = systemStdType(Args[2].getAsType(), "allocator", SM);
  if (!isStandardCharTraits(Args[1].getAsType(), Ctx) || !Allocator ||
      Allocator->getTemplateArgs().size() != 1 ||
      Allocator->getTemplateArgs()[0].getKind() != TemplateArgument::Type ||
      !Ctx.hasSameType(Allocator->getTemplateArgs()[0].getAsType(), Ctx.CharTy))
    return nullptr;
  const auto *Call = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Expression));
  const auto *Method = Call ? Call->getMethodDecl() : nullptr;
  return Method && Method->getIdentifier() && Method->getName() == "c_str" && Method->isConst() &&
                 Method->getParent()->getCanonicalDecl() == String->getCanonicalDecl() &&
                 SM.isInSystemHeader(Method->getLocation()) && Call->getNumArgs() == 0 &&
                 Ctx.hasSameType(Call->getType(), Ctx.getPointerType(Ctx.CharTy.withConst())) &&
                 directVariable(Call->getImplicitObjectArgument()) == Variable
             ? Call : nullptr;
}

static const CXXMemberCallExpr *checkedCarrierRead(const VarDecl &Pointer, const VarDecl &Owner,
                                                  const CXXRecordDecl &Record) {
  const auto *Read = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Pointer.getInit()));
  const auto *Getter = Read ? Read->getMethodDecl() : nullptr;
  if (!Getter || !Getter->getIdentifier() || Getter->getName() != "get" || !Getter->isConst() ||
      Getter->isVirtual() || Getter->getParent()->getCanonicalDecl() != Record.getCanonicalDecl() ||
      Read->getNumArgs() != 0 || directVariable(Read->getImplicitObjectArgument()) != &Owner)
    return nullptr;
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Getter->getBody());
  const auto *Get = Body && Body->size() == 1
                        ? dyn_cast_or_null<CXXMemberCallExpr>(directCall(returnedValue(Body->body_front())))
                        : nullptr;
  const auto *Storage = *Record.getDefinition()->field_begin();
  const auto *Method = Get ? Get->getMethodDecl() : nullptr;
  const auto *StorageRecord = Storage->getType()->getAsCXXRecordDecl();
  const auto *OwnedPointer = StorageRecord && isProvenOwner(*StorageRecord) ? ownerField(*StorageRecord) : nullptr;
  return Method && OwnedPointer && Getter->getASTContext().hasSameType(Read->getType(), OwnedPointer->getType()) &&
                 Method->getParent()->getCanonicalDecl() == StorageRecord->getCanonicalDecl() &&
                 ownerMethod(*Method, OwnedPointer->getType()) == OwnerMethod::Get && Get->getNumArgs() == 0 &&
                 namesStorage(Get->getImplicitObjectArgument(), *Storage)
             ? Read : nullptr;
}

static bool proveGetAttribute(const FunctionDecl &Fn, const CompoundStmt &Body,
                               llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 2 || Body.size() != 5)
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto *Record = Fn.getReturnType()->getAsCXXRecordDecl();
  const auto *Definition = Record ? Record->getDefinition() : nullptr;
  if (!Ctx.hasSameType(Input->getType(), Ctx.getLValueReferenceType(Fn.getReturnType().withConst())) ||
      !Definition || Definition->isUnion() || Definition->getNumBases() ||
      Definition->field_empty() || std::next(Definition->field_begin()) != Definition->field_end())
    return false;
  const auto *Storage = *Definition->field_begin();
  const auto *Destructor = Definition->getDestructor();
  if (Storage->getAccess() != AS_private || Storage->isMutable() || Storage->getType().hasQualifiers() ||
      !Destructor || (!Destructor->isDefaulted() && !Destructor->isImplicit()))
    return false;

  auto Items = Body.body_begin();
  auto Local = [](const Stmt *Item) -> const VarDecl * {
    const auto *Decl = dyn_cast<DeclStmt>(Item);
    const auto *Var = Decl && Decl->isSingleDecl() ? dyn_cast<VarDecl>(Decl->getSingleDecl()) : nullptr;
    return Var && Var->hasLocalStorage() && Var->getType().isConstQualified() &&
                   !Var->getType().isVolatileQualified() ? Var : nullptr;
  };
  const auto *Owner = Local(Items[0]);
  const auto *Copy = Owner && Owner->getInit() ? dyn_cast<CXXConstructExpr>(Owner->getInit()->IgnoreImplicit()) : nullptr;
  if (!Copy || Copy->getNumArgs() != 1 || !Copy->getConstructor()->isCopyConstructor() ||
      !Copy->getConstructor()->isDefaulted() || directVariable(Copy->getArg(0)) != Input ||
      !Ctx.hasSameType(Owner->getType().getUnqualifiedType(), Fn.getReturnType()))
    return false;
  const auto *Attached = attachmentCheck(Items[1], Ctx);
  const auto *Pointer = Local(Items[2]);
  const auto *Read = Pointer ? checkedCarrierRead(*Pointer, *Owner, *Record) : nullptr;
  if (!Attached || !Read || !nullClaimThrows(Items[3], Pointer))
    return false;

  const auto *Result = returnedValue(Items[4]);
  const auto *Adopt = Result ? directCall(Result->IgnoreImplicit()) : nullptr;
  const auto *Adopter = Adopt ? Adopt->getDirectCallee() : nullptr;
  llvm::SmallPtrSet<const Expr *, 4> Verified;
  if (!Adopter || Adopt->getNumArgs() != 1 || !Ctx.hasSameType(Adopt->getType(), Fn.getReturnType()) ||
      adapterKind(*Adopter) != AdapterKind::ReferenceAdopt || !proveReferenceAdopt(*Adopter, Verified))
    return false;
  const auto *Lookup = directCall(Adopt->getArg(0));
  if (!Lookup || !fromCPython(*Lookup, Ctx, "object.h") ||
      Lookup->getDirectCallee()->getName() != "PyObject_GetAttrString" || Lookup->getNumArgs() != 2 ||
      !isCPythonPointer(Lookup->getType(), SM, "_object") || directVariable(Lookup->getArg(0)) != Pointer)
    return false;
  const auto *Name = checkedCString(Lookup->getArg(1), Fn.getParamDecl(1), Ctx);
  if (!Name)
    return false;

  // The local copy keeps the receiver alive through any Python callback.
  // The SDK copies the terminated name and returns one independent claim.
  Operations.insert(Attached);
  Operations.insert(Read);
  Operations.insert(Name);
  Operations.insert(Lookup);
  Operations.insert(Adopt);
  return true;
}

static bool proveRaiseError(const FunctionDecl &Fn, const CompoundStmt &Body,
                             llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  if (!Fn.isNoReturn() || !Fn.getReturnType()->isVoidType() || Fn.getNumParams() != 1 || Body.size() != 3)
    return false;
  auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Set = directCall(Items[1]);
  const auto *Thrown = dyn_cast<Expr>(Items[2]);
  const auto *Throw = Thrown ? dyn_cast<CXXThrowExpr>(Thrown->IgnoreImplicit()) : nullptr;
  if (!Attached || !Set || !fromCPython(*Set, Ctx, "pyerrors.h") ||
      Set->getDirectCallee()->getName() != "PyErr_SetString" || Set->getNumArgs() != 2 ||
      !Set->getType()->isVoidType() || !Throw || !Throw->getSubExpr())
    return false;
  const auto *Exception = builtinException(Set->getArg(0), Ctx);
  const auto *Message = checkedCString(Set->getArg(1), Fn.getParamDecl(0), Ctx);
  if (!Exception || !Message)
    return false;
  Operations.insert(Attached);
  Operations.insert(Exception);
  Operations.insert(Message);
  Operations.insert(Set);
  return true;
}

static const VarDecl *localVariable(const Stmt *Item) {
  const auto *Decl = dyn_cast<DeclStmt>(Item);
  const auto *Var = Decl && Decl->isSingleDecl() ? dyn_cast<VarDecl>(Decl->getSingleDecl()) : nullptr;
  return Var && Var->hasLocalStorage() && !Var->hasAttrs() ? Var : nullptr;
}

static const VarDecl *localConstant(const Stmt *Item) {
  const auto *Var = localVariable(Item);
  return Var && Var->getInit() && Var->getType().isConstQualified() &&
                 !Var->getType().isVolatileQualified() ? Var : nullptr;
}

static const Expr *returnsFalseOn(const Stmt *Item) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Result = Guard ? returnedValue(Guard->getThen()) : nullptr;
  const auto *Boolean = Result ? dyn_cast<CXXBoolLiteralExpr>(Result->IgnoreParenImpCasts()) : nullptr;
  return Boolean && !Boolean->getValue() ? simpleGuardCondition(Guard) : nullptr;
}

static const BinaryOperator *falseReturnCondition(const Stmt *Item) {
  return dyn_cast_or_null<BinaryOperator>(returnsFalseOn(Item));
}

static bool returnsFalseOnNull(const Stmt *Item, const VarDecl *Value) {
  const auto *Test = falseReturnCondition(Item);
  return Test && Test->getOpcode() == BO_EQ && directVariable(Test->getLHS()) == Value &&
         isNullLiteral(Test->getRHS());
}

static bool usesNumberErrorSentinel(const Expr *Value, bool Int) {
  const auto *Minus = Value ? dyn_cast<UnaryOperator>(Value->IgnoreParenImpCasts()) : nullptr;
  if (!Minus || Minus->getOpcode() != UO_Minus)
    return false;
  const auto *Magnitude = Minus->getSubExpr()->IgnoreParenImpCasts();
  if (Int)
    return isInteger(Magnitude, 1);
  const auto *One = dyn_cast<FloatingLiteral>(Magnitude);
  return One && One->getValue().isExactlyValue(1.0);
}

static bool proveNumberConversion(const FunctionDecl &Fn, const Stmt *const *Items,
                                   const VarDecl *Object, bool Int, const ASTContext &Ctx,
                                   llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  if (!nullClaimThrows(Items[3], Object))
    return false;
  const auto *Converted = localConstant(Items[4]);
  const auto *Convert = Converted ? directCall(Converted->getInit()) : nullptr;
  if (!Convert || !fromCPython(*Convert, Ctx, Int ? "longobject.h" : "floatobject.h") ||
      Convert->getDirectCallee()->getName() != (Int ? "PyLong_AsLongLong" : "PyFloat_AsDouble") ||
      Convert->getNumArgs() != 1 || !Ctx.hasSameType(Convert->getType(), Int ? Ctx.LongLongTy : Ctx.DoubleTy) ||
      directVariable(Convert->getArg(0)) != Object)
    return false;
  const auto *Guard = dyn_cast<IfStmt>(Items[5]);
  const auto *And = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  if (!And || And->getOpcode() != BO_LAnd)
    return false;
  const auto *Sentinel = dyn_cast<BinaryOperator>(And->getLHS()->IgnoreParenImpCasts());
  const auto *Pending = dyn_cast<BinaryOperator>(And->getRHS()->IgnoreParenImpCasts());
  const auto *Error = Pending ? errorIndicatorType(Pending->getLHS(), Ctx) : nullptr;
  const auto *FailureExpr = dyn_cast<Expr>(Guard->getThen());
  const auto *Failure = FailureExpr ? dyn_cast<CXXThrowExpr>(FailureExpr->IgnoreImplicit()) : nullptr;
  if (!Sentinel || Sentinel->getOpcode() != BO_EQ || directVariable(Sentinel->getLHS()) != Converted ||
      !usesNumberErrorSentinel(Sentinel->getRHS(), Int) || !Pending || Pending->getOpcode() != BO_NE ||
      !isNullLiteral(Pending->getRHS()) || !Error || !Failure || !Failure->getSubExpr())
    return false;
  const auto *Result = returnedValue(Items[6]);
  if (!Result)
    return false;
  if (Int) {
    const auto *Cast = dyn_cast<CXXStaticCastExpr>(Result->IgnoreParenImpCasts());
    if (!Cast || !Ctx.hasSameType(Cast->getType(), Fn.getReturnType()) ||
        Ctx.getIntWidth(Convert->getType()) != 64 || directVariable(Cast->getSubExpr()) != Converted)
      return false;
  } else if (directVariable(Result) != Converted) {
    return false;
  }
  Operations.insert(Convert);
  Operations.insert(Error);
  return true;
}

static const CallExpr *checkedIsNone(const Stmt *Item, const VarDecl *Object,
                                     const ASTContext &Ctx) {
  const auto *Check = directCall(returnedValue(Item));
  if (!Check || !fromCPython(*Check, Ctx, "object.h") ||
      Check->getDirectCallee()->getName() != "Py_IsNone" || Check->getNumArgs() != 1 ||
      !Ctx.hasSameType(Check->getType(), Ctx.IntTy) || directVariable(Check->getArg(0)) != Object)
    return nullptr;
  return Check;
}

static bool proveBuiltinTypeCheck(const Expr *Expression, const VarDecl *Object,
                                  StringRef Name, StringRef Header,
                                  const ASTContext &Ctx,
                                  llvm::SmallPtrSetImpl<const Expr *> &Operations,
                                  bool Exact = true) {
  const auto *Check = directCall(Expression);
  if (!Check || !fromCPython(*Check, Ctx, "object.h") ||
      !Check->getDirectCallee()->getIdentifier() ||
      Check->getDirectCallee()->getName() != (Exact ? "Py_IS_TYPE" : "PyObject_TypeCheck") ||
      Check->getNumArgs() != 2 ||
      directVariable(Check->getArg(0)) != Object)
    return false;
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Address = addressExpression(Check->getArg(1));
  const auto *Type = Address ? directVariable(Address->getSubExpr()) : nullptr;
  if (!Type || !Type->hasExternalStorage() || !Type->getIdentifier() ||
      Type->getName() != Name || !isCPythonPointer(Address->getType(), SM, "_typeobject"))
    return false;
  for (const VarDecl *Decl : Type->redecls())
    if (!inCPythonHeaders(SM, Decl->getLocation(), Header))
      return false;
  Operations.insert(Address);
  Operations.insert(Address->getSubExpr()->IgnoreParenImpCasts());
  Operations.insert(Check);
  return true;
}

static bool proveExactBuiltinType(const Expr *Expression, const VarDecl *Object,
                                  StringRef Name, StringRef Header, const ASTContext &Ctx,
                                  llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  return proveBuiltinTypeCheck(Expression, Object, Name, Header, Ctx, Operations);
}

static bool provesLegacyPythonVersion(const Stmt *Item, const ASTContext &Ctx);

static bool throwsOnNegativeSize(const Stmt *Item, const VarDecl *Count) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Compare = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  const auto *Expr = Guard ? dyn_cast<clang::Expr>(Guard->getThen()) : nullptr;
  const auto *Throw = Expr ? dyn_cast<CXXThrowExpr>(Expr->IgnoreImplicit()) : nullptr;
  return Compare && Compare->getOpcode() == BO_LT && directVariable(Compare->getLHS()) == Count &&
         isInteger(Compare->getRHS(), 0) && Throw && Throw->getSubExpr();
}

static bool proveSequenceSize(const FunctionDecl &Fn, const Stmt *const *Items, const VarDecl *Object,
                              llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  if (!nullClaimThrows(Items[0], Object))
    return false;
  const auto *Count = localConstant(Items[1]);
  const auto *Call = Count ? directCall(Count->getInit()) : nullptr;
  const auto *Callee = Call ? Call->getDirectCallee() : nullptr;
  if (!Callee || !Callee->getIdentifier() || Call->getNumArgs() != 1 ||
      directVariable(Call->getArg(0)) != Object || !Call->getType()->isSignedIntegerType() ||
      Ctx.getIntWidth(Call->getType()) > Ctx.getIntWidth(Fn.getReturnType()) ||
      !throwsOnNegativeSize(Items[2], Count))
    return false;
  const auto Name = Callee->getName();
  if (!((Name == "PyList_Size" && fromCPython(*Call, Ctx, "listobject.h")) ||
        (Name == "PyTuple_Size" && fromCPython(*Call, Ctx, "tupleobject.h"))))
    return false;
  const auto *Result = returnedValue(Items[3]);
  const auto *Cast = Result ? dyn_cast<CXXStaticCastExpr>(Result->IgnoreParenImpCasts()) : nullptr;
  if (!Cast || !Ctx.hasSameType(Cast->getType(), Fn.getReturnType()) ||
      directVariable(Cast->getSubExpr()) != Count)
    return false;
  Operations.insert(Call);
  return true;
}

static bool proveSequenceItem(const FunctionDecl &Fn, const Stmt *const *Items, unsigned Count,
                              const VarDecl *Object, llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  if (!nullClaimThrows(*Items++, Object))
    return false;
  const bool LegacyList = Count == 5;
  if (LegacyList && !provesLegacyPythonVersion(*Items++, Ctx))
    return false;
  const auto *Slot = localConstant(*Items++);
  const auto *Lookup = Slot ? directCall(Slot->getInit()) : nullptr;
  const auto *Getter = Lookup ? Lookup->getDirectCallee() : nullptr;
  if (!Getter || !Getter->getIdentifier() || Lookup->getNumArgs() != 2 ||
      !isCPythonPointer(Lookup->getType(), Ctx.getSourceManager(), "_object") ||
      !Ctx.hasSameType(Fn.getParamDecl(1)->getType(), Getter->getParamDecl(1)->getType()) ||
      directVariable(Lookup->getArg(0)) != Object || directVariable(Lookup->getArg(1)) != Fn.getParamDecl(1) ||
      !nullClaimThrows(*Items++, Slot))
    return false;
  const auto Name = Getter->getName();
  const bool Strong = Name == "PyList_GetItemRef";
  if (LegacyList ? (Name != "PyList_GetItem" || !fromCPython(*Lookup, Ctx, "listobject.h"))
                 : (Strong ? !fromCPython(*Lookup, Ctx, "listobject.h")
                           : Name != "PyTuple_GetItem" || !fromCPython(*Lookup, Ctx, "tupleobject.h")))
    return false;

  const auto *Result = returnedValue(*Items);
  const auto *Adopt = Result ? directCall(Result->IgnoreImplicit()) : nullptr;
  const auto *Adopter = Adopt ? Adopt->getDirectCallee() : nullptr;
  llvm::SmallPtrSet<const Expr *, 4> Verified;
  if (!Adopter || Adopt->getNumArgs() != 1 || !Ctx.hasSameType(Adopt->getType(), Fn.getReturnType()) ||
      adapterKind(*Adopter) != AdapterKind::ReferenceAdopt || !proveReferenceAdopt(*Adopter, Verified))
    return false;
  const Expr *Reference = Adopt->getArg(0);
  if (!Strong) {
    const auto *Retain = directCall(Reference);
    if (operation(Retain, Ctx) != Operation::Retain || Retain->getNumArgs() != 1)
      return false;
    Reference = Retain->getArg(0);
    if (directVariable(Reference) != Slot)
      return false;
    Operations.insert(Retain);
  } else if (directVariable(Reference) != Slot) {
    return false;
  }
  Operations.insert(Lookup);
  Operations.insert(Adopt);
  return true;
}

static bool proveWriteNumber(const FunctionDecl &Fn, const CompoundStmt &Body,
                             llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  if (Fn.getNumParams() != 1 || Body.size() != 2 ||
      !isCPythonPointer(Fn.getReturnType(), Ctx.getSourceManager(), "_object"))
    return false;
  const auto *Attached = attachmentCheck(Body.body_front(), Ctx);
  const auto *Create = directCall(returnedValue(Body.body_back()));
  if (!Attached || !Create || operation(Create, Ctx) != Operation::Scalar ||
      Create->getNumArgs() != 1 || directVariable(Create->getArg(0)) != Fn.getParamDecl(0))
    return false;
  const auto *Factory = Create->getDirectCallee();
  const auto API = Factory->getName();
  if (API == "PyBool_FromLong" ||
      !Ctx.hasSameType(Factory->getParamDecl(0)->getType(), Fn.getParamDecl(0)->getType()))
    return false;
  Operations.insert(Attached);
  Operations.insert(Create);
  return true;
}

static bool proveScalarAdapter(const FunctionDecl &Fn, const CompoundStmt &Body, AdapterKind Kind,
                               llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const bool None = Kind == AdapterKind::IsNone;
  const bool ExactInt = Kind == AdapterKind::IsExactInt;
  const bool ExactTuple = Kind == AdapterKind::IsExactTuple;
  const bool Predicate = None || ExactInt || ExactTuple;
  const bool Int = Kind == AdapterKind::AsInt64;
  const bool Size = Kind == AdapterKind::SequenceSize;
  const bool Item = Kind == AdapterKind::SequenceItem;
  const auto Result = Fn.getReturnType();
  if (Fn.getNumParams() != (Item ? 2 : 1) ||
      (Int ? (!Result->isSignedIntegerType() || Ctx.getIntWidth(Result) != 64)
           : Item ? !Result->isRecordType()
                  : !Ctx.hasSameType(Result, Predicate ? Ctx.BoolTy : Size ? Ctx.getSizeType() : Ctx.DoubleTy)))
    return false;
  auto Items = Body.body_begin();
  if (None && Body.size() == 3) {
    const auto *Object = Fn.getParamDecl(0);
    const auto *Attached = attachmentCheck(Items[0], Ctx);
    const auto *Check = checkedIsNone(Items[2], Object, Ctx);
    if (!isCPythonPointer(Object->getType(), Ctx.getSourceManager(), "_object") ||
        !Attached || !Check || !returnsFalseOnNull(Items[1], Object))
      return false;
    Operations.insert(Attached);
    Operations.insert(Check);
    return true;
  }
  if (Body.size() != (Predicate ? 5 : 7) && !(Item && Body.size() == 8))
    return false;
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Owner = localConstant(Items[1]);
  const auto *Record = Owner ? Owner->getType()->getAsCXXRecordDecl() : nullptr;
  const auto *Definition = Record ? Record->getDefinition() : nullptr;
  const auto *Source = Fn.getParamDecl(0);
  const auto *Copy = Owner ? dyn_cast<CXXConstructExpr>(Owner->getInit()->IgnoreImplicit()) : nullptr;
  if (!Attached || !Copy || Copy->getNumArgs() != 1 || !Copy->getConstructor()->isCopyConstructor() ||
      !Copy->getConstructor()->isDefaulted() || directVariable(Copy->getArg(0)) != Source ||
      !Ctx.hasSameType(Source->getType(), Ctx.getLValueReferenceType(Owner->getType())) ||
      !Definition || Definition->isUnion() || Definition->getNumBases() || Definition->field_empty() ||
      std::next(Definition->field_begin()) != Definition->field_end())
    return false;
  const auto *Object = localConstant(Items[2]);
  const auto *Read = Object ? checkedCarrierRead(*Object, *Owner, *Record) : nullptr;
  if (!Read)
    return false;

  if (None) {
    const auto *Check = checkedIsNone(Items[4], Object, Ctx);
    if (!returnsFalseOnNull(Items[3], Object) || !Check)
      return false;
    Operations.insert(Check);
  } else if (ExactInt || ExactTuple) {
    if (!returnsFalseOnNull(Items[3], Object) ||
        !proveExactBuiltinType(returnedValue(Items[4]), Object,
                               ExactInt ? "PyLong_Type" : "PyTuple_Type",
                               ExactInt ? "object.h" : "tupleobject.h", Ctx, Operations))
      return false;
  } else if (Size) {
    if (!proveSequenceSize(Fn, Items + 3, Object, Operations))
      return false;
  } else if (Item) {
    if (!proveSequenceItem(Fn, Items + 3, Body.size() - 3, Object, Operations))
      return false;
  } else if (!proveNumberConversion(Fn, Items, Object, Int, Ctx, Operations)) {
    return false;
  }
  Operations.insert(Attached);
  Operations.insert(Read);
  return true;
}

static const CXXMemberCallExpr *readOwnedReference(const Expr *Expression, const VarDecl *Owner,
                                                    const CXXRecordDecl *Record, QualType Claim) {
  const auto *Read = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Expression));
  const auto *Getter = Read ? Read->getMethodDecl() : nullptr;
  return Getter && Getter->getParent()->getCanonicalDecl() == Record->getCanonicalDecl() &&
                 ownerMethod(*Getter, Claim) == OwnerMethod::Get && Read->getNumArgs() == 0 &&
                 directVariable(Read->getImplicitObjectArgument()) == Owner ? Read : nullptr;
}

static bool isPairObjectLock(const FieldDecl &Storage) {
  return Storage.getType()->getAsRecordDecl()->getName() == "PyCriticalSection2";
}

static bool proveObjectLockMember(const CXXMethodDecl &Method, const FieldDecl &Storage,
                                  llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Method.getASTContext();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Method.getBody());
  const auto *Call = Body && Body->size() == 1 ? directCall(Body->body_front()) : nullptr;
  const bool Begin = isa<CXXConstructorDecl>(Method);
  const bool Pair = isPairObjectLock(Storage);
  const unsigned Owners = Pair ? 2 : 1;
  const StringRef Expected = Pair ? (Begin ? "PyCriticalSection2_Begin" : "PyCriticalSection2_End")
                                  : (Begin ? "PyCriticalSection_Begin" : "PyCriticalSection_End");
  if ((!Begin && !isa<CXXDestructorDecl>(Method)) || !Call ||
      !fromCPython(*Call, Ctx, "critical_section.h") ||
      Call->getDirectCallee()->getName() != Expected ||
      Call->getNumArgs() != (Begin ? Owners + 1 : 1) || !Call->getType()->isVoidType())
    return false;
  const auto *Slot = addressExpression(Call->getArg(0));
  if (!Slot || !namesStorage(Slot->getSubExpr(), Storage))
    return false;
  if (Begin) {
    const auto &Ctor = cast<CXXConstructorDecl>(Method);
    const bool DefaultSection = Ctor.getNumCtorInitializers() == 1 &&
        (*Ctor.init_begin())->getMember() == &Storage && !(*Ctor.init_begin())->isWritten();
    const bool DeferredDefaultSection = Ctor.isDependentContext() && Ctor.getNumCtorInitializers() == 0;
    if (Ctor.getNumParams() != Owners || (!DefaultSection && !DeferredDefaultSection))
      return false;
    llvm::SmallVector<const Expr *, 2> Reads;
    for (unsigned I = 0; I < Owners; ++I) {
      const auto *Owner = Ctor.getParamDecl(I);
      const auto *Ref = Owner->getType()->getAs<LValueReferenceType>();
      const QualType Pointee = Ref ? Ref->getPointeeType() : QualType();
      const auto *Reference = Ref ? Pointee->getAsCXXRecordDecl() : nullptr;
      const auto Claim = Call->getArg(I + 1)->getType();
      const auto *Read = Reference ? readOwnedReference(Call->getArg(I + 1), Owner, Reference, Claim) : nullptr;
      if (!Read || !Pointee.isConstQualified() || Pointee.isVolatileQualified() ||
          !isProvenOwner(*Reference) || !isCPythonPointer(Claim, Ctx.getSourceManager(), "_object"))
        return false;
      Reads.push_back(Read);
    }
    if (const auto *Init = Storage.getInClassInitializer())
      if (const auto *Checked = objectLockInitialization(Storage, *Init))
        Operations.insert(Checked);
    Operations.insert(Reads.begin(), Reads.end());
  }
  Operations.insert(Slot);
  Operations.insert(Call);
  return true;
}

static const CallExpr *rejectEqualObjects(const Stmt *Item, const VarDecl *First,
                                          const VarDecl *Second, const ASTContext &Ctx) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  const auto *Terminate = Guard ? directCall(Guard->getThen()) : nullptr;
  if (!Test || Test->getOpcode() != BO_EQ || directVariable(Test->getLHS()) != First ||
      !isTerminatingCall(Terminate, Ctx))
    return nullptr;
  return (Second ? directVariable(Test->getRHS()) == Second : isNullLiteral(Test->getRHS()))
             ? Terminate : nullptr;
}

static const VarDecl *retainLocalOwner(const Stmt *Item, const ParmVarDecl *Object,
                                     const ASTContext &Ctx,
                                     llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Owner = localConstant(Item);
  const auto *Reference = Owner ? Owner->getType()->getAsCXXRecordDecl() : nullptr;
  const auto *Adopt = Owner ? dyn_cast<CXXConstructExpr>(Owner->getInit()->IgnoreImplicit()) : nullptr;
  const auto *Retain = Adopt && Adopt->getNumArgs() == 1 ? directCall(Adopt->getArg(0)) : nullptr;
  if (!Reference || !isProvenOwner(*Reference) || !Retain || operation(Retain, Ctx) != Operation::Retain ||
      directVariable(Retain->getArg(0)) != Object ||
      ownerMethod(*Adopt->getConstructor(), Retain->getType()) != OwnerMethod::Adopt)
    return nullptr;
  Operations.insert(Retain);
  Operations.insert(Adopt);
  return Owner;
}

static bool proveScopedObjectLock(const CXXRecordDecl &Record,
                                 llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Storage = objectLockField(Record);
  const auto *Init = Storage ? Storage->getInClassInitializer() : nullptr;
  const auto *EmptySection = Init ? objectLockInitialization(*Storage, *Init) : nullptr;
  const auto *Function = dyn_cast<FunctionDecl>(Record.getDeclContext());
  const auto *Body = Function ? dyn_cast_or_null<CompoundStmt>(Function->getBody()) : nullptr;
  if (!EmptySection || !Body)
    return false;
  const bool Pair = isPairObjectLock(*Storage);
  const unsigned Count = Pair ? 2 : 1;
  if (Body->size() != (Pair ? 9 : 6) || Function->getNumParams() != Count + 1)
    return false;
  const ASTContext &Ctx = Function->getASTContext();
  auto Item = Body->body_begin();
  const auto *Attached = attachmentCheck(*Item++, Ctx);
  if (!Attached)
    return false;

  llvm::SmallPtrSet<const Expr *, 16> Verified;
  for (unsigned I = 0; I < Count; ++I) {
    const auto *Terminate = rejectEqualObjects(*Item++, Function->getParamDecl(I), nullptr, Ctx);
    if (!Terminate)
      return false;
    Verified.insert(Terminate);
  }
  if (Pair) {
    const auto *Terminate = rejectEqualObjects(*Item++, Function->getParamDecl(0), Function->getParamDecl(1), Ctx);
    if (!Terminate)
      return false;
    Verified.insert(Terminate);
  }
  llvm::SmallVector<const VarDecl *, 2> Owners;
  for (unsigned I = 0; I < Count; ++I) {
    const auto *Owner = retainLocalOwner(*Item++, Function->getParamDecl(I), Ctx, Verified);
    if (!Owner)
      return false;
    Owners.push_back(Owner);
  }

  const auto *LocalClass = dyn_cast<DeclStmt>(*Item++);
  const auto *Lock = localConstant(*Item++);
  if (!LocalClass || !LocalClass->isSingleDecl() || LocalClass->getSingleDecl() != &Record ||
      !Lock || Lock->getType()->getAsCXXRecordDecl() != &Record ||
      returnedCallable(*Item) != Function->getParamDecl(Count))
    return false;
  const auto Members = scopedResourceMembers(*Record.getDefinition(), *Storage);
  if (!Members)
    return false;
  const auto *Constructor = Lock->getInit()->IgnoreImplicit();
  if (const auto *Call = dyn_cast<CXXConstructExpr>(Constructor)) {
    if (Call->getNumArgs() != Count ||
        Call->getConstructor()->getCanonicalDecl() != Members->Constructor->getCanonicalDecl())
      return false;
    for (unsigned I = 0; I < Count; ++I)
      if (directVariable(Call->getArg(I)) != Owners[I])
        return false;
  } else if (const auto *Args = dyn_cast<ParenListExpr>(Constructor); Args && Function->isDependentContext()) {
    if (Args->getNumExprs() != Count)
      return false;
    for (unsigned I = 0; I < Count; ++I)
      if (directVariable(Args->getExpr(I)) != Owners[I])
        return false;
  } else {
    return false;
  }
  if (!proveObjectLockMember(*Members->Constructor, *Storage, Verified) ||
      !proveObjectLockMember(*Members->Destructor, *Storage, Verified))
    return false;

  Operations.insert(Verified.begin(), Verified.end());
  Operations.insert(EmptySection);
  Operations.insert(Attached);
  return true;
}

static bool checksBuiltinSubtype(const BinaryOperator *Test, const VarDecl *Type, unsigned SubtypeBit,
                                 const ASTContext &Ctx, llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Mask = Test ? dyn_cast<BinaryOperator>(Test->getLHS()->IgnoreParenImpCasts()) : nullptr;
  if (!Test || Test->getOpcode() != BO_EQ || !isInteger(Test->getRHS(), 0) ||
      !Mask || Mask->getOpcode() != BO_And)
    return false;
  const auto Flag = Mask->getRHS()->getIntegerConstantExpr(Ctx);
  const auto *Flags = directCall(Mask->getLHS());
  if (!Flag || *Flag != (1ULL << SubtypeBit) || !Flags || !fromCPython(*Flags, Ctx, "object.h") ||
      Flags->getDirectCallee()->getName() != "PyType_GetFlags" || Flags->getNumArgs() != 1 ||
      !Ctx.hasSameType(Flags->getType(), Ctx.UnsignedLongTy))
    return false;
  const auto *Cast = dyn_cast<CXXReinterpretCastExpr>(Flags->getArg(0)->IgnoreParenImpCasts());
  if (!Cast || !isCPythonPointer(Cast->getType(), Ctx.getSourceManager(), "_typeobject") ||
      directVariable(Cast->getSubExpr()) != Type)
    return false;
  Operations.insert(Cast);
  Operations.insert(Flags);
  return true;
}

static const VarDecl *proveBuiltinSubtypePrefix(const ParmVarDecl *Input, const Stmt *const *Items,
                                                const ASTContext &Ctx,
                                                llvm::SmallPtrSetImpl<const Expr *> &Verified,
                                                bool Integer = false) {
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  if (!Attached || !isCPythonPointer(Input->getType(), SM, "_object") || !returnsFalseOnNull(Items[1], Input))
    return nullptr;
  const Stmt *const *TypeChecks = Items + 2;
  if (Integer) {
    const auto *Exact = dyn_cast<IfStmt>(*TypeChecks++);
    const auto *Result = Exact ? returnedValue(Exact->getThen()) : nullptr;
    const auto *True = Result ? dyn_cast<CXXBoolLiteralExpr>(Result->IgnoreParenImpCasts()) : nullptr;
    if (!True || !True->getValue() ||
        !proveExactBuiltinType(simpleGuardCondition(Exact), Input, "PyLong_Type", "object.h", Ctx, Verified))
      return nullptr;
  }
  const auto *Owner = retainLocalOwner(TypeChecks[0], Input, Ctx, Verified);
  if (!Owner)
    return nullptr;
  const auto *Record = Owner->getType()->getAsCXXRecordDecl();
  const auto *Type = localConstant(TypeChecks[1]);
  const auto *Adopt = Type ? dyn_cast<CXXConstructExpr>(Type->getInit()->IgnoreImplicit()) : nullptr;
  const auto *TypeCall = Adopt && Adopt->getNumArgs() == 1 ? directCall(Adopt->getArg(0)) : nullptr;
  if (!TypeCall || !fromCPython(*TypeCall, Ctx, "abstract.h") ||
      TypeCall->getDirectCallee()->getName() != "PyObject_Type" || TypeCall->getNumArgs() != 1 ||
      !readOwnedReference(TypeCall->getArg(0), Owner, Record, Input->getType()) || !Ctx.hasSameType(TypeCall->getType(), Input->getType()) ||
      !Ctx.hasSameType(Type->getType(), Owner->getType()) ||
      ownerMethod(*Adopt->getConstructor(), TypeCall->getType()) != OwnerMethod::Adopt)
    return nullptr;
  const auto *TypeObject = localConstant(TypeChecks[2]);
  const auto *ReadType = TypeObject ? readOwnedReference(TypeObject->getInit(), Type, Record, Input->getType()) : nullptr;
  if (!ReadType || !returnsFalseOnNull(TypeChecks[3], TypeObject) ||
      !checksBuiltinSubtype(falseReturnCondition(TypeChecks[4]), TypeObject, Integer ? 24 : 28, Ctx, Verified))
    return nullptr;

  Verified.insert(Attached);
  Verified.insert(directCall(TypeCall->getArg(0)));
  Verified.insert(TypeCall);
  Verified.insert(Adopt);
  Verified.insert(ReadType);
  return Owner;
}

static bool proveBuiltinSubtype(const FunctionDecl &Fn, const CompoundStmt &Body,
                                llvm::SmallPtrSetImpl<const Expr *> &Operations, bool Integer) {
  const ASTContext &Ctx = Fn.getASTContext();
  if (Fn.getNumParams() != 1 || Body.size() != (Integer ? 9 : 8) ||
      !Ctx.hasSameType(Fn.getReturnType(), Ctx.BoolTy))
    return false;
  const auto *Result = returnedValue(Body.body_back());
  const auto *True = Result ? dyn_cast<CXXBoolLiteralExpr>(Result->IgnoreParenImpCasts()) : nullptr;
  if (!True || !True->getValue())
    return false;
  llvm::SmallPtrSet<const Expr *, 16> Verified;
  if (!proveBuiltinSubtypePrefix(Fn.getParamDecl(0), Body.body_begin(), Ctx, Verified, Integer))
    return false;
  Operations.insert(Verified.begin(), Verified.end());
  return true;
}

static bool proveReadCharacter(const FunctionDecl &Fn, const CompoundStmt &Body,
                               llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  if (Fn.getNumParams() != 4 || Body.size() != 12 || !Ctx.hasSameType(Fn.getReturnType(), Ctx.BoolTy) ||
      !Ctx.hasSameType(Fn.getParamDecl(1)->getType(), Ctx.getLValueReferenceType(Ctx.CharTy)))
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto Items = Body.body_begin();
  llvm::SmallPtrSet<const Expr *, 16> Verified;
  const auto *Owner = proveBuiltinSubtypePrefix(Input, Items, Ctx, Verified);
  if (!Owner)
    return false;
  const auto *Record = Owner->getType()->getAsCXXRecordDecl();

  const auto *SizeTest = falseReturnCondition(Items[7]);
  const auto *Size = SizeTest ? directCall(SizeTest->getLHS()) : nullptr;
  if (!SizeTest || SizeTest->getOpcode() != BO_NE || !isInteger(SizeTest->getRHS(), 1) ||
      !Size || !fromCPython(*Size, Ctx, "unicodeobject.h") ||
      Size->getDirectCallee()->getName() != "PyUnicode_GetLength" || Size->getNumArgs() != 1 ||
      !readOwnedReference(Size->getArg(0), Owner, Record, Input->getType()))
    return false;
  const auto *Value = localConstant(Items[8]);
  const auto *Read = Value ? directCall(Value->getInit()) : nullptr;
  const auto *Range = falseReturnCondition(Items[9]);
  if (!Read || !fromCPython(*Read, Ctx, "unicodeobject.h") || Read->getDirectCallee()->getName() != "PyUnicode_ReadChar" ||
      Read->getNumArgs() != 2 || !readOwnedReference(Read->getArg(0), Owner, Record, Input->getType()) || !isInteger(Read->getArg(1), 0) ||
      !Range || Range->getOpcode() != BO_GT || directVariable(Range->getLHS()) != Value || !isInteger(Range->getRHS(), 255))
    return false;
  const auto *Assign = dyn_cast<BinaryOperator>(Items[10]);
  const auto *Char = Assign ? dyn_cast<CXXStaticCastExpr>(Assign->getRHS()->IgnoreImplicit()) : nullptr;
  const auto *Byte = Char ? dyn_cast<CXXStaticCastExpr>(Char->getSubExprAsWritten()) : nullptr;
  const auto *Result = returnedValue(Items[11]);
  const auto *True = Result ? dyn_cast<CXXBoolLiteralExpr>(Result->IgnoreParenImpCasts()) : nullptr;
  if (!Assign || Assign->getOpcode() != BO_Assign || directVariable(Assign->getLHS()) != Fn.getParamDecl(1) ||
      !Char || !Ctx.hasSameType(Char->getType(), Ctx.CharTy) || !Byte ||
      !Ctx.hasSameType(Byte->getType(), Ctx.UnsignedCharTy) || directVariable(Byte->getSubExpr()) != Value ||
      !True || !True->getValue())
    return false;

  Operations.insert(Verified.begin(), Verified.end());
  Operations.insert(directCall(Size->getArg(0)));
  Operations.insert(directCall(Read->getArg(0)));
  Operations.insert(Size);
  Operations.insert(Read);
  return true;
}

static bool proveDescriptorSlot(const FunctionDecl &Fn, const CompoundStmt &Body,
                                llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  if (Fn.getNumParams() != 1 || Body.size() != 5)
    return false;
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Descriptor = Fn.getParamDecl(0);
  if (!isCPythonPointer(Descriptor->getType(), SM, "_object"))
    return false;
  auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *MissingDescriptor = nullReturnGuard(Items[1], BO_EQ);
  const auto *TypeOwner = localConstant(Items[2]);
  const auto *TypeRecord = TypeOwner ? TypeOwner->getType()->getAsCXXRecordDecl() : nullptr;
  if (!Attached || !MissingDescriptor || directVariable(MissingDescriptor->getLHS()) != Descriptor ||
      !isNullLiteral(MissingDescriptor->getRHS()) || !TypeRecord || !isProvenOwner(*TypeRecord))
    return false;

  const auto *Init = dyn_cast<CXXConstructExpr>(TypeOwner->getInit()->IgnoreImplicit());
  const auto *TypeCall = Init && Init->getNumArgs() == 1 ? directCall(Init->getArg(0)) : nullptr;
  if (!TypeCall || !fromCPython(*TypeCall, Ctx, "abstract.h") ||
      TypeCall->getDirectCallee()->getName() != "PyObject_Type" || TypeCall->getNumArgs() != 1 ||
      directVariable(TypeCall->getArg(0)) != Descriptor || !isCPythonPointer(TypeCall->getType(), SM, "_object") ||
      ownerMethod(*Init->getConstructor(), TypeCall->getType()) != OwnerMethod::Adopt)
    return false;

  const auto *MissingType = nullReturnGuard(Items[3], BO_EQ);
  const auto *Test = MissingType ? readOwnedReference(MissingType->getLHS(), TypeOwner, TypeRecord, TypeCall->getType()) : nullptr;
  const auto *Result = returnedValue(Items[4]);
  const auto *SlotCast = Result ? dyn_cast<CXXReinterpretCastExpr>(Result->IgnoreParenImpCasts()) : nullptr;
  const auto *Lookup = SlotCast ? directCall(SlotCast->getSubExpr()) : nullptr;
  const auto *TypeCast = Lookup && Lookup->getNumArgs() == 2
                             ? dyn_cast<CXXReinterpretCastExpr>(Lookup->getArg(0)->IgnoreParenImpCasts()) : nullptr;
  const auto *Read = TypeCast ? readOwnedReference(TypeCast->getSubExpr(), TypeOwner, TypeRecord, TypeCall->getType()) : nullptr;
  if (!Test || !isNullLiteral(MissingType->getRHS()) || !Read ||
      !isCPythonPointer(TypeCast->getType(), SM, "_typeobject") ||
      !proveSlotBody(Fn, Result, Operations, {}, TypeCast))
    return false;

  // The actual type stays owned until the SDK returns its function pointer.
  // No borrowed PyTypeObject leaves the sequence, and this permits no dispatch.
  Operations.insert(Attached);
  Operations.insert(TypeCall);
  Operations.insert(Init);
  Operations.insert(Test);
  Operations.insert(Read);
  Operations.insert(TypeCast);
  return true;
}

static bool fixedFormatCall(const CallExpr &Call, const ASTContext &Ctx, StringRef Header,
                            StringRef Name, unsigned FixedArgs, unsigned TotalArgs) {
  const auto *API = Call.getDirectCallee();
  if (!API || !API->getIdentifier() || API->getName() != Name || !API->isVariadic() ||
      API->isInvalidDecl() || API->getNumParams() != FixedArgs || Call.getNumArgs() != TotalArgs ||
      !API->getDeclContext()->getRedeclContext()->isTranslationUnit() ||
      !isCPythonPointer(Call.getType(), Ctx.getSourceManager(), "_object"))
    return false;
  for (const FunctionDecl *Decl : API->redecls())
    if (!inCPythonHeaders(Ctx.getSourceManager(), Decl->getLocation(), Header))
      return false;
  return true;
}

static bool isLiteralText(const Expr *Expression, StringRef Text) {
  const auto *Value = dyn_cast<StringLiteral>(Expression->IgnoreParenImpCasts());
  return Value && Value->isOrdinary() && Value->getString() == Text;
}

static bool proveConstructorTypeName(const CallExpr &Name, const ParmVarDecl &Type,
                                    const ASTContext &Ctx,
                                    llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  if (fromCPython(Name, Ctx, "object.h") && Name.getDirectCallee()->getName() == "PyType_GetQualName" &&
      Name.getNumArgs() == 1 && directVariable(Name.getArg(0)) == &Type)
    return true;
  if (!fixedFormatCall(Name, Ctx, "unicodeobject.h", "PyUnicode_FromFormat", 1, 2) ||
      !isLiteralText(Name.getArg(0), "%s"))
    return false;
  const auto *Read = dyn_cast<MemberExpr>(Name.getArg(1)->IgnoreParenImpCasts());
  const auto *Field = Read ? dyn_cast<FieldDecl>(Read->getMemberDecl()) : nullptr;
  if (!Field || !Field->getIdentifier() || Field->getName() != "tp_name" || !Read->isArrow() ||
      directVariable(Read->getBase()) != &Type ||
      !inCPythonHeaders(Ctx.getSourceManager(), Field->getLocation(), "object.h") ||
      !Ctx.hasSameType(Read->getType(), Ctx.getPointerType(Ctx.CharTy.withConst())))
    return false;
  Operations.insert(Read);
  return true;
}

static bool proveConstructorError(const FunctionDecl &Fn, const CompoundStmt &Body,
                                  llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (!Fn.getReturnType()->isVoidType() || Fn.getNumParams() != 2 || Body.size() != 6)
    return false;
  const auto *Type = Fn.getParamDecl(0);
  const auto *Reason = Fn.getParamDecl(1);
  if (!isCPythonPointer(Type->getType(), SM, "_typeobject") || !Ctx.hasSameType(Reason->getType(), Ctx.BoolTy))
    return false;

  auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Guard = dyn_cast<IfStmt>(Items[1]);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  const auto *EmptyReturn = Guard ? dyn_cast<ReturnStmt>(Guard->getThen()) : nullptr;
  const auto *Owner = localConstant(Items[2]);
  const auto *Record = Owner ? Owner->getType()->getAsCXXRecordDecl() : nullptr;
  if (!Attached || !Test || Test->getOpcode() != BO_EQ || directVariable(Test->getLHS()) != Type ||
      !isNullLiteral(Test->getRHS()) || !EmptyReturn || EmptyReturn->getRetValue() ||
      !Record || !isProvenOwner(*Record))
    return false;

  const auto *Init = dyn_cast<CXXConstructExpr>(Owner->getInit()->IgnoreImplicit());
  const auto *Name = Init && Init->getNumArgs() == 1 ? directCall(Init->getArg(0)) : nullptr;
  if (!Name || !isCPythonPointer(Name->getType(), SM, "_object") ||
      ownerMethod(*Init->getConstructor(), Name->getType()) != OwnerMethod::Adopt)
    return false;
  llvm::SmallPtrSet<const Expr *, 8> Verified;
  if (!proveConstructorTypeName(*Name, *Type, Ctx, Verified))
    return false;

  const auto *NameGuard = dyn_cast<IfStmt>(Items[3]);
  const auto *NameTest = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(NameGuard));
  const auto *NameReturn = NameGuard ? dyn_cast<ReturnStmt>(NameGuard->getThen()) : nullptr;
  const auto *FirstRead = NameTest ? readOwnedReference(NameTest->getLHS(), Owner, Record, Name->getType()) : nullptr;
  if (!NameTest || NameTest->getOpcode() != BO_EQ || !FirstRead || !isNullLiteral(NameTest->getRHS()) ||
      !NameReturn || NameReturn->getRetValue())
    return false;

  const auto *Suffix = localConstant(Items[4]);
  const auto *Choice = Suffix ? dyn_cast<ConditionalOperator>(Suffix->getInit()->IgnoreParenImpCasts()) : nullptr;
  if (!Choice || directVariable(Choice->getCond()) != Reason ||
      !isLiteralText(Choice->getTrueExpr(), "() takes no arguments") ||
      !isLiteralText(Choice->getFalseExpr(), " cannot be constructed"))
    return false;

  const auto *Discard = dyn_cast<CStyleCastExpr>(Items[5]);
  const auto *Format = Discard && Discard->getCastKind() == CK_ToVoid ? directCall(Discard->getSubExpr()) : nullptr;
  if (!Format || !fixedFormatCall(*Format, Ctx, "pyerrors.h", "PyErr_Format", 2, 4) ||
      !isLiteralText(Format->getArg(1), "%U%s") || directVariable(Format->getArg(3)) != Suffix)
    return false;
  const auto *Exception = directVariable(Format->getArg(0));
  const auto *SecondRead = readOwnedReference(Format->getArg(2), Owner, Record, Name->getType());
  if (!Exception || !Exception->getIdentifier() || Exception->getName() != "PyExc_TypeError" ||
      !Exception->hasExternalStorage() || !SecondRead)
    return false;
  for (const VarDecl *Decl : Exception->redecls())
    if (!inCPythonHeaders(SM, Decl->getLocation(), "pyerrors.h"))
      return false;

  Operations.insert(Verified.begin(), Verified.end());
  Operations.insert(Attached);
  Operations.insert(Name);
  Operations.insert(Init);
  Operations.insert(FirstRead);
  Operations.insert(SecondRead);
  Operations.insert(Format->getArg(0)->IgnoreParenImpCasts());
  Operations.insert(Format);
  return true;
}

static const Expr *returnsEmptyReferenceOn(const Stmt *Item, const FunctionDecl &Fn) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Test = simpleGuardCondition(Guard);
  const auto *Empty = Guard ? returnedClaimConstruction(Guard->getThen()) : nullptr;
  return Test && Empty && Empty->getNumArgs() == 1 && isNullLiteral(Empty->getArg(0)) &&
                 Fn.getASTContext().hasSameType(Empty->getType(), Fn.getReturnType()) ? Test : nullptr;
}

static const BinaryOperator *emptyReferenceGuard(const Stmt *Item, const FunctionDecl &Fn) {
  const auto *Test = dyn_cast_or_null<BinaryOperator>(returnsEmptyReferenceOn(Item, Fn));
  return Test && Test->getOpcode() == BO_EQ && isNullLiteral(Test->getRHS()) ? Test : nullptr;
}

static bool proveIndexReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                               llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const auto *OwnerType = Fn.getReturnType()->getAsCXXRecordDecl();
  if (Fn.getNumParams() != 1 || Body.size() != 5 || !OwnerType || !isProvenOwner(*OwnerType))
    return false;
  const auto Items = Body.body_begin();
  const auto *Input = Fn.getParamDecl(0);
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Missing = emptyReferenceGuard(Items[1], Fn);
  const auto *Check = directCall(negatedOperand(returnsEmptyReferenceOn(Items[2], Fn)));
  if (!Attached || !isCPythonPointer(Input->getType(), Ctx.getSourceManager(), "_object") ||
      !Missing || directVariable(Missing->getLHS()) != Input ||
      !Check || !fromCPython(*Check, Ctx, "abstract.h") ||
      Check->getDirectCallee()->getName() != "PyIndex_Check" || Check->getNumArgs() != 1 ||
      directVariable(Check->getArg(0)) != Input)
    return false;
  llvm::SmallPtrSet<const Expr *, 8> Verified;
  const auto *Owner = retainLocalOwner(Items[3], Input, Ctx, Verified);
  const auto *Adopt = returnedClaimConstruction(Items[4]);
  const auto *Index = Adopt && Adopt->getNumArgs() == 1 ? directCall(Adopt->getArg(0)) : nullptr;
  if (!Owner || !Index || !fromCPython(*Index, Ctx, "abstract.h") ||
      Index->getDirectCallee()->getName() != "PyNumber_Index" || Index->getNumArgs() != 1 ||
      !Ctx.hasSameType(Owner->getType().getUnqualifiedType(), Fn.getReturnType()) ||
      !Ctx.hasSameType(Index->getType(), Input->getType()) ||
      !Ctx.hasSameType(Adopt->getType(), Fn.getReturnType()) ||
      ownerMethod(*Adopt->getConstructor(), Index->getType()) != OwnerMethod::Adopt ||
      !readOwnedReference(Index->getArg(0), Owner, OwnerType, Input->getType()))
    return false;
  Operations.insert(Verified.begin(), Verified.end());
  Operations.insert(Attached);
  Operations.insert(Check);
  Operations.insert(directCall(Index->getArg(0)));
  Operations.insert(Index);
  Operations.insert(Adopt);
  return true;
}

static bool proveIsTypeReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                                 llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  if (Fn.getNumParams() != 1 || Body.size() != 4 || !Ctx.hasSameType(Fn.getReturnType(), Ctx.BoolTy))
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto *Reference = Input->getType()->getAs<LValueReferenceType>();
  const auto Type = Reference ? Reference->getPointeeType() : QualType();
  const auto *Owner = Reference ? Type->getAsCXXRecordDecl() : nullptr;
  if (!Owner || !Type.isConstQualified() || Type.isVolatileQualified() || !isProvenOwner(*Owner))
    return false;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Object = localConstant(Items[1]);
  const auto Claim = Object ? Object->getType().getUnqualifiedType() : QualType();
  if (!Attached || !Object || !isCPythonPointer(Claim, Ctx.getSourceManager(), "_object") ||
      !returnsFalseOnNull(Items[2], Object))
    return false;
  const auto *Read = readOwnedReference(Object->getInit(), Input, Owner, Claim);
  const auto *Result = returnedValue(Items[3]);
  const auto *Compare = Result ? dyn_cast<BinaryOperator>(Result->IgnoreParenImpCasts()) : nullptr;
  const auto *Check = Compare ? directCall(Compare->getLHS()) : nullptr;
  if (!Read || !Compare || Compare->getOpcode() != BO_NE || !isInteger(Compare->getRHS(), 0) ||
      !Check || !fromCPython(*Check, Ctx, "object.h") || Check->getDirectCallee()->getName() != "PyType_Check" ||
      Check->getNumArgs() != 1 || directVariable(Check->getArg(0)) != Object)
    return false;
  Operations.insert(Attached);
  Operations.insert(Read);
  Operations.insert(Check);
  return true;
}

static bool proveNativeRecordAddress(const FunctionDecl &Fn, const CompoundStmt &Body,
                                     llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  if (Fn.getNumParams() != 1 || Body.size() != 1)
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const QualType Source = Input->getType();
  const QualType Result = Fn.getReturnType();
  const ASTContext &Ctx = Fn.getASTContext();
  if (!Source->isPointerType() || !Source->getPointeeType()->isVoidType() ||
      !Source->getPointeeType().isConstQualified() || Source->getPointeeType().isVolatileQualified() ||
      !Result->isUnsignedIntegerType() || Ctx.getTypeSize(Source) != Ctx.getTypeSize(Result))
    return false;
  const auto *Return = returnedValue(Body.body_front());
  const auto *Convert = Return ? dyn_cast<CXXReinterpretCastExpr>(Return->IgnoreParenImpCasts()) : nullptr;
  if (!Convert || Convert->getCastKind() != CK_PointerToIntegral ||
      !Ctx.hasSameType(Convert->getType(), Result) || directVariable(Convert->getSubExpr()) != Input)
    return false;
  // This exposes an integer identity; a conversion back to a pointer is never part of the proof.
  Operations.insert(Convert);
  return true;
}

static bool proveWeakReferenceTarget(const FunctionDecl &Fn, const CompoundStmt &Body,
                                     llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 1 || (Body.size() != 4 && Body.size() != 5))
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const QualType InputType = Input->getType().getNonReferenceType();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Input->getType()->isLValueReferenceType() || !InputType.isConstQualified() ||
      InputType.isVolatileQualified() || !Owner || !isProvenOwner(*Owner) ||
      !Ctx.hasSameUnqualifiedType(InputType, Fn.getReturnType()))
    return false;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Target = localVariable(Items[1]);
  if (!Attached || !Target || !isCPythonPointer(Target->getType(), SM, "_object"))
    return false;
  const QualType Claim = Target->getType();
  const auto *Result = returnedClaimConstruction(Body.body_back());
  if (!Result || Result->getNumArgs() != 1 ||
      !Ctx.hasSameType(Result->getType(), Fn.getReturnType()) ||
      ownerMethod(*Result->getConstructor(), Claim) != OwnerMethod::Adopt)
    return false;

  llvm::SmallPtrSet<const Expr *, 8> Verified;
  const CallExpr *Lookup = nullptr;
  if (Body.size() == 4) {
    const auto *Status = dyn_cast_or_null<BinaryOperator>(returnsEmptyReferenceOn(Items[2], Fn));
    Lookup = Status ? directCall(Status->getLHS()) : nullptr;
    if (!Lookup || Status->getOpcode() != BO_NE || !isInteger(Status->getRHS(), 1) ||
        !fromCPython(*Lookup, Ctx, "weakrefobject.h") ||
        Lookup->getDirectCallee()->getName() != "PyWeakref_GetRef" || Lookup->getNumArgs() != 2 ||
        !isNullLiteral(Target->getInit()) || !Ctx.hasSameType(Lookup->getType(), Ctx.IntTy) ||
        directVariable(Result->getArg(0)) != Target)
      return false;
    const auto *Output = addressExpression(Lookup->getArg(1));
    if (!Output || directVariable(Output->getSubExpr()) != Target ||
        !Ctx.hasSameType(Output->getType(), Ctx.getPointerType(Claim)))
      return false;
    Verified.insert(Output);
  } else {
    // The borrowed accessor is valid only for the legacy, GIL-protected SDK.
    // Modern SDKs have the independent strong-reference entry point.
    const auto StrongAPI = Ctx.getTranslationUnitDecl()->lookup(
        DeclarationName(&Ctx.Idents.get("PyWeakref_GetRef")));
    for (const NamedDecl *Decl : StrongAPI)
      if (inCPythonHeaders(SM, Decl->getLocation(), "weakrefobject.h"))
        return false;
    Lookup = directCall(Target->getInit());
    const auto *Null = emptyReferenceGuard(Items[2], Fn);
    const auto *None = directCall(returnsEmptyReferenceOn(Items[3], Fn));
    const auto *Retain = directCall(Result->getArg(0));
    if (!Lookup || !fromCPython(*Lookup, Ctx, "weakrefobject.h") ||
        Lookup->getDirectCallee()->getName() != "PyWeakref_GetObject" || Lookup->getNumArgs() != 1 ||
        !Ctx.hasSameType(Lookup->getType(), Claim) ||
        !Null || directVariable(Null->getLHS()) != Target ||
        !None || !fromCPython(*None, Ctx, "object.h") ||
        None->getDirectCallee()->getName() != "Py_IsNone" || None->getNumArgs() != 1 ||
        directVariable(None->getArg(0)) != Target ||
        !Retain || operation(Retain, Ctx) != Operation::Retain ||
        Retain->getNumArgs() != 1 || directVariable(Retain->getArg(0)) != Target)
      return false;
    Verified.insert(None);
    Verified.insert(Retain);
  }
  const auto *Read = readOwnedReference(Lookup->getArg(0), Input, Owner, Claim);
  if (!Read)
    return false;
  Operations.insert(Verified.begin(), Verified.end());
  const Expr *Proved[] = {Attached, Read, Lookup, Result};
  Operations.insert(std::begin(Proved), std::end(Proved));
  return true;
}

static bool proveOwnedTupleAccess(const FunctionDecl &Fn, const CompoundStmt &Body,
                                  AdapterKind Kind, llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const bool Item = Kind == AdapterKind::OwnedTupleItem;
  if (Fn.getNumParams() != (Item ? 2 : 1) || Body.size() != 4)
    return false;
  const auto &Ctx = Fn.getASTContext();
  const auto *Owner = Fn.getParamDecl(0);
  const auto *Ref = Owner->getType()->getAs<LValueReferenceType>();
  const auto Type = Ref ? Ref->getPointeeType() : QualType();
  const auto *Record = Ref ? Type->getAsCXXRecordDecl() : nullptr;
  if (!Record || !Type.isConstQualified() || Type.isVolatileQualified() || !isProvenOwner(*Record))
    return false;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Tuple = localConstant(Items[1]);
  const auto Claim = Tuple ? Tuple->getType().getUnqualifiedType() : QualType();
  if (!Attached || !Tuple || !isCPythonPointer(Claim, Ctx.getSourceManager(), "_object"))
    return false;
  const auto *Read = readOwnedReference(Tuple->getInit(), Owner, Record, Claim);
  const auto *Guard = dyn_cast<IfStmt>(Items[2]);
  const auto *Condition = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  if (!Read || !Condition || Condition->getOpcode() != BO_EQ ||
      directVariable(Condition->getLHS()) != Tuple || !isNullLiteral(Condition->getRHS()))
    return false;

  if (Item) {
    const auto *Init = returnedClaimConstruction(Items[3]);
    const auto *Keep = Init && Init->getNumArgs() == 1 ? directCall(Init->getArg(0)) : nullptr;
    if (!emptyReferenceGuard(Items[2], Fn) || !Keep ||
        !Ctx.hasSameUnqualifiedType(Init->getType(), Type) ||
        !Ctx.hasSameType(Init->getType(), Fn.getReturnType()) ||
        ownerMethod(*Init->getConstructor(), Claim) != OwnerMethod::Adopt ||
        operation(Keep, Ctx) != Operation::RetainNullable || Keep->getNumArgs() != 1)
      return false;
    const auto *Lookup = directCall(Keep->getArg(0));
    if (!Lookup || !fromCPython(*Lookup, Ctx, "tupleobject.h") ||
        Lookup->getDirectCallee()->getName() != "PyTuple_GetItem" || Lookup->getNumArgs() != 2 ||
        !Ctx.hasSameType(Lookup->getType(), Claim) ||
        !Ctx.hasSameType(Lookup->getDirectCallee()->getParamDecl(1)->getType(), Fn.getParamDecl(1)->getType()) ||
        directVariable(Lookup->getArg(0)) != Tuple || directVariable(Lookup->getArg(1)) != Fn.getParamDecl(1))
      return false;
    Operations.insert(Init);
    Operations.insert(Keep);
    Operations.insert(Lookup);
  } else {
    const auto *Failed = returnedValue(Guard->getThen());
    const auto *Sentinel = Failed ? dyn_cast<UnaryOperator>(Failed->IgnoreParenImpCasts()) : nullptr;
    const auto *Size = directCall(returnedValue(Items[3]));
    if (!Sentinel || Sentinel->getOpcode() != UO_Minus || !isInteger(Sentinel->getSubExpr(), 1) ||
        !Size || !fromCPython(*Size, Ctx, "tupleobject.h") ||
        Size->getDirectCallee()->getName() != "PyTuple_Size" || Size->getNumArgs() != 1 ||
        !Ctx.hasSameType(Size->getType(), Fn.getReturnType()) || directVariable(Size->getArg(0)) != Tuple)
      return false;
    Operations.insert(Size);
  }
  Operations.insert(Attached);
  Operations.insert(Read);
  return true;
}

static bool proveTypeModuleReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                                     llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 3 || Fn.getNumParams() != 1)
    return false;
  const auto *Type = Fn.getParamDecl(0);
  auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Test = emptyReferenceGuard(Items[1], Fn);
  const auto *Init = returnedClaimConstruction(Items[2]);
  if (!isCPythonPointer(Type->getType(), SM, "_typeobject") || !Attached ||
      !Test || directVariable(Test->getLHS()) != Type ||
      !Init || Init->getNumArgs() != 1 || !Ctx.hasSameType(Init->getType(), Fn.getReturnType()))
    return false;

  const auto *Claim = directCall(Init->getArg(0));
  if (!Claim || !isCPythonPointer(Claim->getType(), SM, "_object") ||
      ownerMethod(*Init->getConstructor(), Claim->getType()) != OwnerMethod::Adopt)
    return false;
  const bool Retained = operation(Claim, Ctx) == Operation::RetainNullable;
  const auto *Lookup = Retained ? directCall(Claim->getArg(0)) : Claim;
  if (!Lookup || !fromCPython(*Lookup, Ctx, "object.h") ||
      !isCPythonPointer(Lookup->getType(), SM, "_object") || Lookup->getNumArgs() == 0 ||
      directVariable(Lookup->getArg(0)) != Type)
    return false;
  const StringRef Name = Lookup->getDirectCallee()->getName();
  if (Lookup->getNumArgs() == 1) {
    if (!Retained || Name != "PyType_GetModule")
      return false;
  } else {
    if (Lookup->getNumArgs() != 2 || Name != (Retained ? "PyType_GetModuleByDef" : "PyType_GetModuleByToken"))
      return false;
    const auto *Address = addressExpression(Lookup->getArg(1));
    const auto *Definition = Address ? directVariable(Address->getSubExpr()) : nullptr;
    if (!Definition || !Definition->hasGlobalStorage() || Definition->isLocalVarDecl() ||
        Definition->getTLSKind() != VarDecl::TLS_None)
      return false;
    const bool DefinitionToken = hasMarker(*Definition, "safe_cxx.cpython.static_table") &&
                                 isCPythonPointer(Address->getType(), SM, "PyModuleDef");
    const bool StaticToken = !Retained && Definition->isConstexpr() &&
                             Ctx.hasSameType(Definition->getType(), Ctx.CharTy.withConst());
    if (!DefinitionToken && !StaticToken)
      return false;
    Operations.insert(Address);
  }
  Operations.insert(Attached);
  Operations.insert(Lookup);
  Operations.insert(Claim);
  Operations.insert(Init);
  return true;
}

static bool proveReplaceOwnedReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                                       llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  const auto *Field = Owner && isProvenOwner(*Owner) ? ownerField(*Owner) : nullptr;
  if (!Field || Fn.getNumParams() != 2 || Body.size() != 4)
    return false;
  const auto *Destination = Fn.getParamDecl(0);
  const auto *Incoming = Fn.getParamDecl(1);
  if (!Ctx.hasSameType(Destination->getType(), Ctx.getLValueReferenceType(Fn.getReturnType())) ||
      !Ctx.hasSameType(Incoming->getType(), Fn.getReturnType()))
    return false;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Previous = localVariable(Items[1]);
  if (!Attached || !Previous || !Previous->getInit() ||
      !Ctx.hasSameType(Previous->getType(), Fn.getReturnType()))
    return false;
  const auto *Moved = forwardedMoveSource(Previous->getInit(), *Owner);
  if (!Moved || directVariable(Moved) != Destination)
    return false;

  const auto *Reset = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Items[2]));
  const auto *ResetMethod = Reset ? Reset->getMethodDecl() : nullptr;
  if (!ResetMethod || Reset->getNumArgs() != 1 ||
      ResetMethod->getParent()->getCanonicalDecl() != Owner->getCanonicalDecl() ||
      ownerMethod(*ResetMethod, Field->getType()) != OwnerMethod::Reset ||
      directVariable(Reset->getImplicitObjectArgument()) != Destination)
    return false;
  const auto *Release = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Reset->getArg(0)));
  const auto *ReleaseMethod = Release ? Release->getMethodDecl() : nullptr;
  if (!ReleaseMethod || Release->getNumArgs() != 0 ||
      ReleaseMethod->getParent()->getCanonicalDecl() != Owner->getCanonicalDecl() ||
      ownerMethod(*ReleaseMethod, Field->getType()) != OwnerMethod::Release ||
      directVariable(Release->getImplicitObjectArgument()) != Incoming)
    return false;

  const auto *Result = returnedValue(Items[3]);
  const auto *Move = Result ? dyn_cast<CXXConstructExpr>(Result->IgnoreImplicit()) : nullptr;
  const auto *Returned = Move && Move->getNumArgs() == 1 && Move->getConstructor()->isMoveConstructor() &&
                                 Ctx.hasSameType(Move->getType(), Fn.getReturnType()) ? Move->getArg(0) : Result;
  if (!Returned || directVariable(Returned) != Previous)
    return false;

  // The checked move empties the destination before reset. Reset consumes the
  // incoming strong claim, and the displaced claim leaves with the result.
  Operations.insert(Attached);
  Operations.insert(Release);
  Operations.insert(Reset);
  return true;
}

static bool proveRegisteredBaseModule(const FunctionDecl &Fn, const CompoundStmt &Body,
                                       llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 6 || Fn.getNumParams() != 1)
    return false;
  const auto *Base = Fn.getParamDecl(0);
  const auto *Reference = Base->getType()->getAs<LValueReferenceType>();
  if (!Reference || !Reference->getPointeeType().isConstQualified() ||
      !Ctx.hasSameUnqualifiedType(Reference->getPointeeType(), Fn.getReturnType()))
    return false;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Check = directCall(negatedOperand(returnsEmptyReferenceOn(Items[1], Fn)));
  const auto *CheckFn = Check ? Check->getDirectCallee() : nullptr;
  const auto *Module = localVariable(Items[2]);
  if (!Attached || !CheckFn || Check->getNumArgs() != 1 || directVariable(Check->getArg(0)) != Base ||
      adapterKind(*CheckFn) != AdapterKind::IsTypeReference || !hasProvenCPythonAdapter(*CheckFn) ||
      !Module || !Module->getInit() || !Ctx.hasSameType(Module->getType(), Fn.getReturnType()))
    return false;
  const auto *Lookup = directCall(Module->getInit()->IgnoreImplicit());
  const auto *LookupFn = Lookup ? Lookup->getDirectCallee() : nullptr;
  const auto *TypeCast = Lookup && Lookup->getNumArgs() == 1
                            ? dyn_cast<CXXReinterpretCastExpr>(Lookup->getArg(0)->IgnoreParenImpCasts()) : nullptr;
  const auto *BaseRead = TypeCast ? directCall(TypeCast->getSubExpr()) : nullptr;
  if (!LookupFn || !TypeCast || !BaseRead || adapterKind(*LookupFn) != AdapterKind::TypeModuleReference ||
      !hasProvenCPythonAdapter(*LookupFn) || !isCPythonPointer(TypeCast->getType(), SM, "_typeobject") ||
      !isCPythonPointer(BaseRead->getType(), SM, "_object") ||
      !readOwnedReference(BaseRead, Base, Owner, BaseRead->getType()))
    return false;

  const auto *Missing = dyn_cast<IfStmt>(Items[3]);
  const auto *Null = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Missing));
  const auto *Failure = Missing ? dyn_cast<CompoundStmt>(Missing->getThen()) : nullptr;
  const auto *Clear = Failure && Failure->size() == 2 ? directCall(Failure->body_front()) : nullptr;
  const auto *ClearFn = Clear ? Clear->getDirectCallee() : nullptr;
  const auto *Empty = Clear ? returnedClaimConstruction(Failure->body_back()) : nullptr;
  if (!Null || Null->getOpcode() != BO_EQ || !isNullLiteral(Null->getRHS()) ||
      !readOwnedReference(Null->getLHS(), Module, Owner, BaseRead->getType()) ||
      !ClearFn || Clear->getNumArgs() != 0 || !Clear->getType()->isVoidType() ||
      adapterKind(*ClearFn) != AdapterKind::ErrorIndicator || !hasProvenCPythonAdapter(*ClearFn) ||
      !Empty || Empty->getNumArgs() != 1 || !isNullLiteral(Empty->getArg(0)) ||
      !Ctx.hasSameType(Empty->getType(), Fn.getReturnType()))
    return false;

  const auto *Identity = dyn_cast_or_null<BinaryOperator>(returnsEmptyReferenceOn(Items[4], Fn));
  const auto *ReadDefinition = Identity ? directCall(Identity->getLHS()) : nullptr;
  const auto *ExpectedAddress = Identity ? addressExpression(Identity->getRHS()) : nullptr;
  const auto *Expected = ExpectedAddress ? directVariable(ExpectedAddress->getSubExpr()) : nullptr;
  if (!Identity || Identity->getOpcode() != BO_NE || !ReadDefinition ||
      !fromCPython(*ReadDefinition, Ctx, "moduleobject.h") ||
      ReadDefinition->getDirectCallee()->getName() != "PyModule_GetDef" || ReadDefinition->getNumArgs() != 1 ||
      !readOwnedReference(ReadDefinition->getArg(0), Module, Owner, BaseRead->getType()) ||
      !isCPythonPointer(ReadDefinition->getType(), SM, "PyModuleDef") || !Expected ||
      !Ctx.hasSameType(ExpectedAddress->getType(), ReadDefinition->getType()) ||
      !Expected->hasGlobalStorage() || Expected->isLocalVarDecl() || Expected->getTLSKind() != VarDecl::TLS_None ||
      !Expected->getIdentifier() || Expected->getName() != "skbind_module" ||
      !hasMarker(*Expected, "safe_cxx.cpython.static_table"))
    return false;

  const auto *Result = returnedValue(Body.body_back());
  const auto *Move = Result ? dyn_cast<CXXConstructExpr>(Result->IgnoreImplicit()) : nullptr;
  const auto *Returned = Move && Move->getNumArgs() == 1 && Move->getConstructor()->isMoveConstructor() &&
                                 Ctx.hasSameType(Move->getType(), Fn.getReturnType()) ? Move->getArg(0) : Result;
  if (!Returned || directVariable(Returned) != Module)
    return false;

  // The cast follows the successful type predicate and the definition query
  // uses the strong module returned by the SDK. Neither borrowed pointer escapes.
  Operations.insert(Attached);
  Operations.insert(TypeCast);
  Operations.insert(ReadDefinition);
  Operations.insert(ExpectedAddress);
  return true;
}

static bool proveObjectModuleReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                                       llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 5 || Fn.getNumParams() != 1)
    return false;
  auto Items = Body.body_begin();
  const auto *Object = Fn.getParamDecl(0);
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *MissingObject = emptyReferenceGuard(Items[1], Fn);
  const auto *Type = localConstant(Items[2]);
  if (!isCPythonPointer(Object->getType(), SM, "_object") || !Attached || !MissingObject ||
      directVariable(MissingObject->getLHS()) != Object || !Type ||
      !Ctx.hasSameUnqualifiedType(Type->getType(), Fn.getReturnType()))
    return false;

  const auto *Init = dyn_cast<CXXConstructExpr>(Type->getInit()->IgnoreImplicit());
  const auto *TypeCall = Init && Init->getNumArgs() == 1 ? directCall(Init->getArg(0)) : nullptr;
  if (!TypeCall || !fromCPython(*TypeCall, Ctx, "abstract.h") ||
      TypeCall->getDirectCallee()->getName() != "PyObject_Type" || TypeCall->getNumArgs() != 1 ||
      directVariable(TypeCall->getArg(0)) != Object || !isCPythonPointer(TypeCall->getType(), SM, "_object") ||
      ownerMethod(*Init->getConstructor(), TypeCall->getType()) != OwnerMethod::Adopt)
    return false;
  const auto *MissingType = emptyReferenceGuard(Items[3], Fn);
  const auto *Test = MissingType ? readOwnedReference(MissingType->getLHS(), Type, Owner, TypeCall->getType()) : nullptr;
  const auto *Result = returnedValue(Items[4]);
  const auto *Lookup = Result ? directCall(Result->IgnoreImplicit()) : nullptr;
  const auto *Callee = Lookup ? Lookup->getDirectCallee() : nullptr;
  const auto *Cast = Lookup && Lookup->getNumArgs() == 1
                         ? dyn_cast<CXXReinterpretCastExpr>(Lookup->getArg(0)->IgnoreParenImpCasts()) : nullptr;
  const auto *Read = Cast ? readOwnedReference(Cast->getSubExpr(), Type, Owner, TypeCall->getType()) : nullptr;
  if (!Test || !Read || !Callee || !Callee->getDefinition() || Callee->isExternC() ||
      Callee->getNumParams() != 1 || Callee->isVariadic() ||
      !isCPythonPointer(Cast->getType(), SM, "_typeobject") ||
      !Ctx.hasSameType(Callee->getParamDecl(0)->getType(), Cast->getType()) ||
      !Ctx.hasSameType(Lookup->getType(), Fn.getReturnType()))
    return false;

  // Only the SDK's type result may be cast. The call using that type still
  // undergoes the ordinary safety and lifetime checks.
  Operations.insert(Attached);
  Operations.insert(TypeCall);
  Operations.insert(Init);
  Operations.insert(Test);
  Operations.insert(Read);
  Operations.insert(Cast);
  return true;
}

static bool proveUnicodeEncoder(const FunctionDecl &Fn, const CompoundStmt &Body,
                                llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 3 || Fn.getNumParams() != 1)
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto *Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Missing = emptyReferenceGuard(Items[1], Fn);
  const auto *Result = returnedClaimConstruction(Items[2]);
  const auto *Encode = Result && Result->getNumArgs() == 1 ? directCall(Result->getArg(0)) : nullptr;
  if (!Attached || !Missing || directVariable(Missing->getLHS()) != Input ||
      !isCPythonPointer(Input->getType(), SM, "_object") || !Encode ||
      !fromCPython(*Encode, Ctx, "unicodeobject.h") || !Encode->getDirectCallee()->isExternC() ||
      Encode->getDirectCallee()->getName() != "PyUnicode_AsEncodedString" || Encode->getNumArgs() != 3 ||
      directVariable(Encode->getArg(0)) != Input || !isCPythonPointer(Encode->getType(), SM, "_object") ||
      !Ctx.hasSameType(Result->getType(), Fn.getReturnType()) ||
      ownerMethod(*Result->getConstructor(), Encode->getType()) != OwnerMethod::Adopt)
    return false;
  const auto *Encoding = Encode->getArg(1);
  const auto *Errors = Encode->getArg(2);
  if (!(isLiteralText(Encoding, "utf-16-le") && isLiteralText(Errors, "surrogatepass")) &&
      !(isLiteralText(Encoding, "utf-8") && isLiteralText(Errors, "surrogateescape")))
    return false;

  const Expr *Verified[] = {Attached, Encode, Result};
  Operations.insert(std::begin(Verified), std::end(Verified));
  return true;
}

static bool proveRegistrationReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                                       AdapterKind Kind, llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 3 || Fn.getNumParams() != 1)
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Missing = emptyReferenceGuard(Items[1], Fn);
  const auto *Result = returnedClaimConstruction(Items[2]);
  const auto *Acquire = Result && Result->getNumArgs() == 1 ? directCall(Result->getArg(0)) : nullptr;
  if (!Attached || !Missing || directVariable(Missing->getLHS()) != Input ||
      !isCPythonPointer(Input->getType(), SM, "_object") || !Acquire || Acquire->getNumArgs() != 1 ||
      directVariable(Acquire->getArg(0)) != Input || !isCPythonPointer(Acquire->getType(), SM, "_object") ||
      !Ctx.hasSameType(Result->getType(), Fn.getReturnType()) ||
      ownerMethod(*Result->getConstructor(), Acquire->getType()) != OwnerMethod::Adopt)
    return false;
  if (Kind == AdapterKind::RetainModuleName) {
    if (!fromCPython(*Acquire, Ctx, "moduleobject.h") ||
        Acquire->getDirectCallee()->getName() != "PyModule_GetNameObject")
      return false;
  } else if (operation(Acquire, Ctx) != Operation::Retain) {
    return false;
  }
  Operations.insert(Attached);
  Operations.insert(Acquire);
  Operations.insert(Result);
  return true;
}

static bool proveBytesReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                                 llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 7 || Fn.getNumParams() != 1)
    return false;
  const auto *Input = Fn.getParamDecl(0);
  QualType Claim = Input->getType();
  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *MissingInput = emptyReferenceGuard(Items[1], Fn);
  if (!Attached || !MissingInput || directVariable(MissingInput->getLHS()) != Input ||
      !isCPythonPointer(Claim, Ctx.getSourceManager(), "_object"))
    return false;

  const auto *TypeOwner = localConstant(Items[2]);
  const auto *AcquireType = TypeOwner ? dyn_cast_or_null<CXXConstructExpr>(TypeOwner->getInit()) : nullptr;
  const auto *TypeCall = AcquireType && AcquireType->getNumArgs() == 1 ? directCall(AcquireType->getArg(0)) : nullptr;
  if (!TypeCall || !fromCPython(*TypeCall, Ctx, "abstract.h") || TypeCall->getDirectCallee()->getName() != "PyObject_Type" ||
      TypeCall->getNumArgs() != 1 || directVariable(TypeCall->getArg(0)) != Input ||
      !Ctx.hasSameType(TypeCall->getType(), Claim) ||
      !Ctx.hasSameType(TypeOwner->getType().getUnqualifiedType(), Fn.getReturnType()) ||
      ownerMethod(*AcquireType->getConstructor(), Claim) != OwnerMethod::Adopt)
    return false;

  const auto *Type = localConstant(Items[3]);
  const auto *ReadType = Type ? readOwnedReference(Type->getInit(), TypeOwner, Owner, Claim) : nullptr;
  const auto *MissingType = emptyReferenceGuard(Items[4], Fn);
  const auto *WrongType = dyn_cast_or_null<BinaryOperator>(returnsEmptyReferenceOn(Items[5], Fn));
  llvm::SmallPtrSet<const Expr *, 8> Verified;
  if (!ReadType || !MissingType || directVariable(MissingType->getLHS()) != Type ||
      !checksBuiltinSubtype(WrongType, Type, 27, Ctx, Verified))
    return false;

  const auto *Result = returnedClaimConstruction(Items[6]);
  const auto *Retain = Result && Result->getNumArgs() == 1 ? directCall(Result->getArg(0)) : nullptr;
  if (!Retain || operation(Retain, Ctx) != Operation::Retain || directVariable(Retain->getArg(0)) != Input ||
      !Ctx.hasSameType(Result->getType(), Fn.getReturnType()) ||
      ownerMethod(*Result->getConstructor(), Claim) != OwnerMethod::Adopt)
    return false;
  Operations.insert(Verified.begin(), Verified.end());
  const Expr *Proved[] = {Attached, AcquireType, TypeCall, ReadType, Result, Retain};
  Operations.insert(std::begin(Proved), std::end(Proved));
  return true;
}

static bool proveSequenceSnapshot(const FunctionDecl &Fn, const CompoundStmt &Body,
                                   llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 9 || Fn.getNumParams() != 1)
    return false;
  const auto *Input = Fn.getParamDecl(0);
  QualType Claim = Input->getType();
  if (!isCPythonPointer(Claim, Ctx.getSourceManager(), "_object"))
    return false;
  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Null = emptyReferenceGuard(Items[1], Fn);
  if (!Attached || !Null || directVariable(Null->getLHS()) != Input)
    return false;

  const auto InspectClaim = [&](const CXXConstructExpr *Construction) -> const CallExpr * {
    if (!Construction || Construction->getNumArgs() != 1 ||
        !Ctx.hasSameType(Construction->getType().getUnqualifiedType(), Fn.getReturnType()) ||
        ownerMethod(*Construction->getConstructor(), Claim) != OwnerMethod::Adopt)
      return nullptr;
    const auto *Call = directCall(Construction->getArg(0));
    return Call && Call->getNumArgs() == 1 && Ctx.hasSameType(Call->getType(), Claim) ? Call : nullptr;
  };
  const auto RetainsInput = [&](const CallExpr *Call) {
    return Call && operation(Call, Ctx) == Operation::Retain && directVariable(Call->getArg(0)) == Input;
  };

  llvm::SmallPtrSet<const Expr *, 16> Verified;
  const auto *Tuple = dyn_cast<IfStmt>(Items[2]);
  const auto *List = dyn_cast<IfStmt>(Items[3]);
  if (!proveExactBuiltinType(simpleGuardCondition(Tuple), Input, "PyTuple_Type", "tupleobject.h", Ctx, Verified) ||
      !proveExactBuiltinType(simpleGuardCondition(List), Input, "PyList_Type", "listobject.h", Ctx, Verified))
    return false;
  const auto *TupleClaim = returnedClaimConstruction(Tuple->getThen());
  const auto *ListClaim = returnedClaimConstruction(List->getThen());
  const auto *Retain = InspectClaim(TupleClaim);
  const auto *CopyList = InspectClaim(ListClaim);
  if (!RetainsInput(Retain) || !CopyList || !fromCPython(*CopyList, Ctx, "listobject.h") ||
      CopyList->getDirectCallee()->getName() != "PyList_AsTuple" || directVariable(CopyList->getArg(0)) != Input)
    return false;

  const auto *Unicode = dyn_cast<IfStmt>(Items[4]);
  const auto *Bytes = dyn_cast<IfStmt>(Items[5]);
  const auto *NonSequence = dyn_cast<IfStmt>(Items[6]);
  const auto *Check = directCall(negatedOperand(simpleGuardCondition(NonSequence)));
  if (!returnsEmptyReferenceOn(Unicode, Fn) || !returnsEmptyReferenceOn(Bytes, Fn) ||
      !returnsEmptyReferenceOn(NonSequence, Fn) ||
      !proveExactBuiltinType(simpleGuardCondition(Unicode), Input, "PyUnicode_Type", "unicodeobject.h", Ctx, Verified) ||
      !proveExactBuiltinType(simpleGuardCondition(Bytes), Input, "PyBytes_Type", "bytesobject.h", Ctx, Verified) ||
      !Check || !fromCPython(*Check, Ctx, "abstract.h") || Check->getDirectCallee()->getName() != "PySequence_Check" ||
      Check->getNumArgs() != 1 || !Ctx.hasSameType(Check->getType(), Ctx.IntTy) || directVariable(Check->getArg(0)) != Input)
    return false;

  const auto *Receiver = localConstant(Items[7]);
  const auto *Keep = Receiver ? dyn_cast_or_null<CXXConstructExpr>(Receiver->getInit()) : nullptr;
  const auto *KeepInput = InspectClaim(Keep);
  const auto *Result = returnedClaimConstruction(Items[8]);
  const auto *Snapshot = InspectClaim(Result);
  if (!RetainsInput(KeepInput) || !Snapshot || !fromCPython(*Snapshot, Ctx, "abstract.h") ||
      Snapshot->getDirectCallee()->getName() != "PySequence_Tuple")
    return false;
  const auto *Read = readOwnedReference(Snapshot->getArg(0), Receiver, Owner, Claim);
  if (!Read)
    return false;

  Operations.insert(Verified.begin(), Verified.end());
  const Expr *Proved[] = {Attached, TupleClaim, Retain, ListClaim, CopyList, Check, Keep, KeepInput, Result, Snapshot, Read};
  Operations.insert(std::begin(Proved), std::end(Proved));
  return true;
}

static const CXXMemberCallExpr *checkedBufferMember(const Expr *Expression, const ParmVarDecl *Input,
                                                   const CXXRecordDecl &View, StringRef Member,
                                                   const SourceManager &SM) {
  const auto *Call = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Expression));
  const auto *Method = Call ? Call->getMethodDecl() : nullptr;
  return Method && Method->getIdentifier() && Method->getName() == Member && Method->isConst() &&
                 Method->getParent()->getCanonicalDecl() == View.getCanonicalDecl() &&
                 SM.isInSystemHeader(Method->getLocation()) && Call->getNumArgs() == 0 &&
                 directVariable(Call->getImplicitObjectArgument()) == Input ? Call : nullptr;
}

static bool isStandardConstByte(QualType Type, const ASTContext &Ctx) {
  const auto *Enum = Type->getAs<EnumType>();
  const auto *Declaration = Enum ? Enum->getDecl()->getDefinition() : nullptr;
  return Declaration && Declaration->isScoped() && Declaration->getIdentifier() &&
         Declaration->getName() == "byte" && Declaration->isInStdNamespace() &&
         Ctx.getSourceManager().isInSystemHeader(Declaration->getLocation()) &&
         Ctx.hasSameType(Declaration->getIntegerType(), Ctx.UnsignedCharTy) &&
         Ctx.hasSameType(Type, Ctx.getCanonicalTagType(Declaration).withConst());
}

static bool proveCopyFromView(const FunctionDecl &Fn, const CompoundStmt &Body, AdapterKind Kind,
                              llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 1 || Body.size() != 5)
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const bool Filesystem = Kind == AdapterKind::WriteFilesystemUTF8;
  const bool Unicode = Filesystem || Kind == AdapterKind::WriteUTF8;
  const bool NativeBytes = Kind == AdapterKind::WriteBytes;
  const bool FloatByteArray = Kind == AdapterKind::MakeFloatByteArray;
  const bool RepresentationBytes = NativeBytes || FloatByteArray;
  const auto *Span = Unicode ? nullptr : systemStdType(Input->getType(), "span", SM);
  const auto *View = Span ? Span : systemStdType(Input->getType(), "basic_string_view", SM);
  if (!View || (RepresentationBytes && !Span))
    return false;
  const TemplateArgumentList &Args = View->getTemplateArgs();
  if (Args.size() != 2 || Args[0].getKind() != TemplateArgument::Type)
    return false;
  const QualType Element = Args[0].getAsType();
  const bool SpanElement = NativeBytes ? isStandardConstByte(Element, Ctx)
                           : FloatByteArray ? Ctx.hasSameType(Element, Ctx.FloatTy.withConst())
                                            : Ctx.hasSameType(Element, Ctx.CharTy.withConst());
  if (Span ? (!SpanElement ||
              Args[1].getKind() != TemplateArgument::Integral || !Args[1].getAsIntegral().isAllOnes())
           : (!Ctx.hasSameType(Args[0].getAsType(), Ctx.CharTy) || Args[1].getKind() != TemplateArgument::Type ||
              !isStandardCharTraits(Args[1].getAsType(), Ctx)))
    return false;

  auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Limit = localConstant(Items[1]);
  const auto *Length = localConstant(Items[2]);
  const auto *Size = Length ? checkedBufferMember(Length->getInit(), Input, *View, "size", SM) : nullptr;
  if (!Attached || !Limit || !Limit->isConstexpr() || !Length || !Size ||
      !Ctx.hasSameType(Size->getType(), Ctx.getSizeType()) ||
      !Ctx.hasSameType(Length->getType().getUnqualifiedType(), Ctx.getSizeType()) ||
      !Ctx.hasSameType(Limit->getType().getUnqualifiedType(), Ctx.getSizeType()))
    return false;

  const auto *Guard = dyn_cast<IfStmt>(Items[3]);
  const auto *Compare = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  if (!Compare || Compare->getOpcode() != BO_GT || directVariable(Compare->getLHS()) != Length ||
      directVariable(Compare->getRHS()) != Limit)
    return false;

  const auto *Result = returnedValue(Items[4]);
  const auto *Write = Result ? directCall(Result->IgnoreImplicit()) : nullptr;
  if (!Write || !Ctx.hasSameType(Write->getType(), Fn.getReturnType()))
    return false;
  llvm::SmallPtrSet<const Expr *, 4> Verified;
  const CallExpr *Copy = Write;
  const CallExpr *Failure = nullptr;
  if (Unicode || NativeBytes) {
    const auto *FailureValue = returnedValue(Guard->getThen());
    Failure = FailureValue ? directCall(FailureValue->IgnoreImplicit()) : nullptr;
    const auto *Error = Failure ? Failure->getDirectCallee() : nullptr;
    const auto *Definition = Error ? Error->getDefinition() : nullptr;
    const auto *ErrorBody = Definition ? dyn_cast<CompoundStmt>(Definition->getBody()) : nullptr;
    if (!ErrorBody || !Ctx.hasSameType(Failure->getType(), Fn.getReturnType()) ||
        adapterKind(*Definition) != AdapterKind::ErrorIndicator ||
        !proveErrorIndicator(*Definition, *ErrorBody, Verified))
      return false;
  } else {
    const auto *FailureExpr = dyn_cast<Expr>(Guard->getThen());
    const auto *Failure = FailureExpr ? dyn_cast<CXXThrowExpr>(FailureExpr->IgnoreImplicit()) : nullptr;
    const auto *Adopter = Write->getDirectCallee();
    if (!Failure || !Failure->getSubExpr() || !Adopter || Write->getNumArgs() != 1 ||
        adapterKind(*Adopter) != AdapterKind::ReferenceAdopt || !proveReferenceAdopt(*Adopter, Verified))
      return false;
    Copy = directCall(Write->getArg(0));
  }
  const char *Entry = Unicode ? "PyUnicode_FromStringAndSize" : "PyBytes_FromStringAndSize";
  const char *Header = Unicode ? "unicodeobject.h" : "bytesobject.h";
  if (Filesystem)
    Entry = "PyUnicode_DecodeUTF8";
  if (FloatByteArray) {
    Entry = "PyByteArray_FromStringAndSize";
    Header = "bytearrayobject.h";
  }
  if (!Copy || !fromCPython(*Copy, Ctx, Header) ||
      Copy->getDirectCallee()->getName() != Entry || Copy->getNumArgs() != (Filesystem ? 3u : 2u) ||
      !isCPythonPointer(Copy->getType(), SM, "_object"))
    return false;
  if (Filesystem) {
    const auto *Errors = dyn_cast<StringLiteral>(Copy->getArg(2)->IgnoreParenImpCasts());
    if (!Errors || !Errors->isOrdinary() || Errors->getString() != "surrogateescape")
      return false;
  }

  QualType SignedSize = Copy->getDirectCallee()->getParamDecl(1)->getType();
  const auto *Cast = dyn_cast<CXXStaticCastExpr>(Copy->getArg(1)->IgnoreParenImpCasts());
  Expr::EvalResult Max;
  if (!SignedSize->isSignedIntegerType() || !Cast || !Ctx.hasSameType(Cast->getType(), SignedSize) ||
      !Limit->getInit()->EvaluateAsInt(Max, Ctx) || Max.Val.getInt().isNegative())
    return false;
  const Expr *Count = Cast->getSubExpr();
  unsigned MaximumBits = Max.Val.getInt().getActiveBits();
  if (FloatByteArray) {
    const auto *Product = dyn_cast<BinaryOperator>(Count->IgnoreParenImpCasts());
    const auto *Width = Product ? dyn_cast<UnaryExprOrTypeTraitExpr>(Product->getRHS()->IgnoreParenImpCasts())
                                : nullptr;
    if (!Product || Product->getOpcode() != BO_Mul || !Ctx.hasSameType(Product->getType(), Ctx.getSizeType()) ||
        !Width || Width->getKind() != UETT_SizeOf || !Width->isArgumentType() ||
        !Ctx.hasSameType(Width->getArgumentType(), Ctx.FloatTy) ||
        Ctx.getTypeSizeInChars(Ctx.FloatTy).getQuantity() != 4)
      return false;
    Count = Product->getLHS();
    MaximumBits += 2;
  }
  if (directVariable(Count) != Length || MaximumBits > Ctx.getIntWidth(Ctx.getSizeType()) ||
      MaximumBits >= Ctx.getIntWidth(SignedSize))
    return false;

  const auto *DataArg = dyn_cast<ConditionalOperator>(Copy->getArg(0)->IgnoreParenImpCasts());
  const auto *Zero = DataArg ? dyn_cast<BinaryOperator>(DataArg->getCond()->IgnoreParenImpCasts()) : nullptr;
  const auto *Empty = DataArg ? dyn_cast<StringLiteral>(DataArg->getTrueExpr()->IgnoreParenImpCasts()) : nullptr;
  const Expr *DataExpr = DataArg ? DataArg->getFalseExpr() : nullptr;
  const QualType Chars = Ctx.getPointerType(Ctx.CharTy.withConst());
  const CXXReinterpretCastExpr *Representation = nullptr;
  if (RepresentationBytes) {
    Representation = DataExpr ? dyn_cast<CXXReinterpretCastExpr>(DataExpr->IgnoreParenImpCasts()) : nullptr;
    if (!Representation || Representation->getCastKind() != CK_BitCast ||
        !Ctx.hasSameType(Representation->getType(), Chars))
      return false;
    DataExpr = Representation->getSubExpr();
  }
  const auto *Data = DataExpr ? checkedBufferMember(DataExpr, Input, *View, "data", SM) : nullptr;
  const QualType ExpectedData = RepresentationBytes ? Ctx.getPointerType(Element) : Chars;
  if (!Zero || Zero->getOpcode() != BO_EQ || directVariable(Zero->getLHS()) != Length ||
      !isInteger(Zero->getRHS(), 0) || !Empty || !Empty->isOrdinary() || Empty->getLength() != 0 || !Data ||
      !Ctx.hasSameType(Data->getType(), ExpectedData))
    return false;

  // The byte count and data come from one view. The conversion fits the SDK
  // size type, and even an empty view supplies a non-null input to the copy.
  Operations.insert(Attached);
  Operations.insert(Size);
  Operations.insert(Data);
  Operations.insert(Cast);
  Operations.insert(Copy);
  Operations.insert(Write);
  if (Representation)
    Operations.insert(Representation);
  if (Failure)
    Operations.insert(Failure);
  return true;
}

// UTF-16 decoding consumes exactly two representation bytes per code unit
// and returns a fresh Unicode claim. The temporary byte order cannot escape.
static bool proveWriteUTF16(const FunctionDecl &Fn, const CompoundStmt &Body,
                             llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 1 || Body.size() != 6 || !isCPythonPointer(Fn.getReturnType(), SM, "_object"))
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto *View = systemStdType(Input->getType(), "basic_string_view", SM);
  if (!View || View->getTemplateArgs().size() != 2 || View->getTemplateArgs()[0].getKind() != TemplateArgument::Type ||
      View->getTemplateArgs()[1].getKind() != TemplateArgument::Type ||
      !Ctx.hasSameType(View->getTemplateArgs()[0].getAsType(), Ctx.Char16Ty) ||
      !isStandardCharTraits(View->getTemplateArgs()[1].getAsType(), Ctx, Ctx.Char16Ty) ||
      Ctx.getTypeSizeInChars(Ctx.Char16Ty).getQuantity() != 2)
    return false;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Limit = localConstant(Items[1]);
  const auto *Length = localConstant(Items[2]);
  const auto *Size = Length ? checkedBufferMember(Length->getInit(), Input, *View, "size", SM) : nullptr;
  if (!Attached || !Limit || !Limit->isConstexpr() || !Length || !Size ||
      !Ctx.hasSameType(Size->getType(), Ctx.getSizeType()) ||
      !Ctx.hasSameType(Length->getType().getUnqualifiedType(), Ctx.getSizeType()) ||
      !Ctx.hasSameType(Limit->getType().getUnqualifiedType(), Ctx.getSizeType()))
    return false;

  const auto *Guard = dyn_cast<IfStmt>(Items[3]);
  const auto *Compare = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  const auto *Failure = Guard ? directCall(returnedValue(Guard->getThen())) : nullptr;
  const auto *Handler = Failure ? Failure->getDirectCallee() : nullptr;
  if (!Compare || Compare->getOpcode() != BO_GT || directVariable(Compare->getLHS()) != Length ||
      directVariable(Compare->getRHS()) != Limit || !Handler ||
      adapterKind(*Handler) != AdapterKind::ErrorIndicator || !hasProvenCPythonAdapter(*Handler) ||
      !Ctx.hasSameType(Failure->getType(), Fn.getReturnType()))
    return false;

  const auto *Order = localVariable(Items[4]);
  Expr::EvalResult Endian;
  const int ExpectedEndian = Ctx.getTargetInfo().isBigEndian() ? 1 : -1;
  if (!Order || !Ctx.hasSameType(Order->getType(), Ctx.IntTy) || !Order->getInit() ||
      !Order->getInit()->EvaluateAsInt(Endian, Ctx) || Endian.Val.getInt().getSExtValue() != ExpectedEndian)
    return false;
  const auto *Decode = directCall(returnedValue(Items[5]));
  if (!Decode || Decode->getNumArgs() != 4 || !fromCPython(*Decode, Ctx, "unicodeobject.h") ||
      Decode->getDirectCallee()->getName() != "PyUnicode_DecodeUTF16" ||
      !Ctx.hasSameType(Decode->getType(), Fn.getReturnType()))
    return false;

  const auto *InputArg = dyn_cast<ConditionalOperator>(Decode->getArg(0)->IgnoreParenImpCasts());
  const auto *Zero = InputArg ? dyn_cast<BinaryOperator>(InputArg->getCond()->IgnoreParenImpCasts()) : nullptr;
  const auto *Empty = InputArg ? dyn_cast<StringLiteral>(InputArg->getTrueExpr()->IgnoreParenImpCasts()) : nullptr;
  const auto *Bytes = InputArg ? dyn_cast<CXXReinterpretCastExpr>(InputArg->getFalseExpr()->IgnoreParenImpCasts()) : nullptr;
  const auto *Data = Bytes ? checkedBufferMember(Bytes->getSubExpr(), Input, *View, "data", SM) : nullptr;
  if (!Zero || Zero->getOpcode() != BO_EQ || directVariable(Zero->getLHS()) != Length ||
      !isInteger(Zero->getRHS(), 0) || !Empty || !Empty->isOrdinary() || Empty->getLength() || !Data ||
      !Ctx.hasSameType(Data->getType(), Ctx.getPointerType(Ctx.Char16Ty.withConst())) ||
      !Ctx.hasSameType(Bytes->getType(), Ctx.getPointerType(Ctx.CharTy.withConst())))
    return false;

  const QualType SignedSize = Decode->getDirectCallee()->getParamDecl(1)->getType();
  const auto *Signed = dyn_cast<CXXStaticCastExpr>(Decode->getArg(1)->IgnoreParenImpCasts());
  const auto *Product = Signed ? dyn_cast<BinaryOperator>(Signed->getSubExpr()->IgnoreParenImpCasts()) : nullptr;
  const auto *Width = Product ? dyn_cast<UnaryExprOrTypeTraitExpr>(Product->getRHS()->IgnoreParenImpCasts()) : nullptr;
  Expr::EvalResult Max;
  if (!SignedSize->isSignedIntegerType() || !Signed || !Ctx.hasSameType(Signed->getType(), SignedSize) ||
      !Product || Product->getOpcode() != BO_Mul || directVariable(Product->getLHS()) != Length ||
      !Width || Width->getKind() != UETT_SizeOf || !Width->isArgumentType() ||
      !Ctx.hasSameType(Width->getArgumentType(), Ctx.Char16Ty) ||
      !Limit->getInit()->EvaluateAsInt(Max, Ctx) || Max.Val.getInt().isNegative() ||
      Max.Val.getInt().getActiveBits() + 1 >= Ctx.getIntWidth(SignedSize))
    return false;

  const auto *Errors = dyn_cast<StringLiteral>(Decode->getArg(2)->IgnoreParenImpCasts());
  const auto *Slot = addressExpression(Decode->getArg(3));
  if (!Errors || !Errors->isOrdinary() || Errors->getString() != "surrogatepass" ||
      !Slot || directVariable(Slot->getSubExpr()) != Order)
    return false;
  Operations.insert(Attached);
  Operations.insert(Size);
  Operations.insert(Failure);
  Operations.insert(Data);
  Operations.insert(Bytes);
  Operations.insert(Signed);
  Operations.insert(Slot);
  Operations.insert(Decode);
  return true;
}

static bool cpythonMacro(SourceLocation Loc, StringRef Header, StringRef Name, const ASTContext &Ctx) {
  const SourceManager &SM = Ctx.getSourceManager();
  return Loc.isMacroID() && inCPythonHeaders(SM, Loc, Header) &&
         Lexer::getImmediateMacroName(Loc, SM, Ctx.getLangOpts()) == Name;
}

static bool provesLegacyPythonVersion(const Stmt *Item, const ASTContext &Ctx) {
  const auto *Decl = dyn_cast<DeclStmt>(Item);
  const auto *Assert = Decl && Decl->isSingleDecl() ? dyn_cast<StaticAssertDecl>(Decl->getSingleDecl()) : nullptr;
  const auto *Both = Assert ? dyn_cast<BinaryOperator>(Assert->getAssertExpr()->IgnoreParenImpCasts()) : nullptr;
  const auto *Major = Both ? dyn_cast<BinaryOperator>(Both->getLHS()->IgnoreParenImpCasts()) : nullptr;
  const auto *Minor = Both ? dyn_cast<BinaryOperator>(Both->getRHS()->IgnoreParenImpCasts()) : nullptr;
  return Both && Both->getOpcode() == BO_LAnd && Major && Major->getOpcode() == BO_EQ &&
         Minor && Minor->getOpcode() == BO_LT && !Assert->isFailed() &&
         cpythonMacro(Major->getLHS()->getExprLoc(), "patchlevel.h", "PY_MAJOR_VERSION", Ctx) &&
         cpythonMacro(Minor->getLHS()->getExprLoc(), "patchlevel.h", "PY_MINOR_VERSION", Ctx) &&
         isInteger(Major->getLHS(), 3) && isInteger(Major->getRHS(), 3) &&
         isInteger(Minor->getRHS(), 13);
}

static bool proveLegacyDictionaryReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                                           llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  const unsigned Count = Fn.getNumParams();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 3 || (Count != 2 && Count != 3))
    return false;
  const auto *Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[1], Ctx);
  const auto *Result = returnedClaimConstruction(Items[2]);
  if (!provesLegacyPythonVersion(Items[0], Ctx) || !Attached || !Result ||
      Result->getNumArgs() != 1 || !Ctx.hasSameType(Result->getType(), Fn.getReturnType()))
    return false;
  const auto *Retain = directCall(Result->getArg(0));
  if (operation(Retain, Ctx) != Operation::RetainNullable)
    return false;
  const auto *Lookup = directCall(Retain->getArg(0));
  if (!Lookup || !fromCPython(*Lookup, Ctx, "dictobject.h") ||
      !Lookup->getDirectCallee()->isExternC() ||
      Lookup->getDirectCallee()->getName() != (Count == 2 ? "PyDict_GetItemWithError" : "PyDict_SetDefault") ||
      Lookup->getNumArgs() != Count || !isCPythonPointer(Lookup->getType(), SM, "_object") ||
      ownerMethod(*Result->getConstructor(), Lookup->getType()) != OwnerMethod::Adopt)
    return false;
  for (unsigned I = 0; I < Count; ++I)
    if (!isCPythonPointer(Fn.getParamDecl(I)->getType(), SM, "_object") ||
        directVariable(Lookup->getArg(I)) != Fn.getParamDecl(I))
      return false;

  // The legacy SDK requires the GIL for this lookup. Retain the borrowed
  // result immediately, with no possible Python call before the increment.
  const Expr *Verified[] = {Attached, Lookup, Retain, Result};
  Operations.insert(std::begin(Verified), std::end(Verified));
  return true;
}

static bool proveDictionaryDefaultMethod(const FunctionDecl &Fn, const CompoundStmt &Body,
                                         llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!Owner || !isProvenOwner(*Owner) || Body.size() != 2 || Fn.getNumParams() != 3)
    return false;
  const auto *Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Result = returnedClaimConstruction(Items[1]);
  const auto *Call = Result && Result->getNumArgs() == 1 ? directCall(Result->getArg(0)) : nullptr;
  if (!Attached || !Call ||
      !(fixedFormatCall(*Call, Ctx, "abstract.h", "PyObject_CallMethod", 3, 5) ||
        fixedFormatCall(*Call, Ctx, "abstract.h", "_PyObject_CallMethod_SizeT", 3, 5)) ||
      !Call->getDirectCallee()->isExternC() || !isLiteralText(Call->getArg(1), "setdefault") ||
      !isLiteralText(Call->getArg(2), "OO") || !Ctx.hasSameType(Result->getType(), Fn.getReturnType()) ||
      ownerMethod(*Result->getConstructor(), Call->getType()) != OwnerMethod::Adopt)
    return false;
  const unsigned ArgumentPositions[] = {0, 3, 4};
  for (unsigned I = 0; I < Fn.getNumParams(); ++I)
    if (!isCPythonPointer(Fn.getParamDecl(I)->getType(), SM, "_object") ||
        directVariable(Call->getArg(ArgumentPositions[I])) != Fn.getParamDecl(I))
      return false;

  // The format passes two existing references and returns a new result.
  const Expr *Verified[] = {Attached, Call, Result};
  Operations.insert(std::begin(Verified), std::end(Verified));
  return true;
}

static const Stmt *protectedCPythonAccess(const CompoundStmt &Block, const VarDecl &Object,
                                      const ASTContext &Ctx,
                                      llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  auto Items = Block.body_begin();
  // The GIL build's SDK macros may expand to braces alone.
  if (Block.size() == 2 && isa<NullStmt>(Items[0]) &&
      cpythonMacro(Block.getLBracLoc(), "critical_section.h", "Py_BEGIN_CRITICAL_SECTION", Ctx) &&
      cpythonMacro(Block.getRBracLoc(), "critical_section.h", "Py_END_CRITICAL_SECTION", Ctx))
    return Items[1];
  if (Block.size() != 4)
    return nullptr;
  const auto *Lock = localVariable(Items[0]);
  const auto *Init = Lock && Lock->getInit()
                         ? dyn_cast<InitListExpr>(Lock->getInit()->IgnoreImplicit()) : nullptr;
  const auto *Written = Init && Init->getSyntacticForm() ? Init->getSyntacticForm() : Init;
  const auto *Type = Lock ? Lock->getType()->getAsRecordDecl() : nullptr;
  if (!Type || !Type->getIdentifier() || Type->getName() != "PyCriticalSection" ||
      !inCPythonHeaders(Ctx.getSourceManager(), Type->getLocation(), "critical_section.h") ||
      !Written || Written->getNumInits() || !Lock->getType().isTriviallyCopyableType(Ctx))
    return nullptr;
  const auto *Begin = directCall(Items[1]);
  const auto *End = directCall(Items[3]);
  if (!Begin || !End || !fromCPython(*Begin, Ctx, "critical_section.h") ||
      !fromCPython(*End, Ctx, "critical_section.h") ||
      Begin->getDirectCallee()->getName() != "PyCriticalSection_Begin" ||
      End->getDirectCallee()->getName() != "PyCriticalSection_End" || Begin->getNumArgs() != 2 || End->getNumArgs() != 1)
    return nullptr;
  const auto *LockBegin = addressExpression(Begin->getArg(0));
  const auto *LockEnd = addressExpression(End->getArg(0));
  if (!LockBegin || !LockEnd || directVariable(LockBegin->getSubExpr()) != Lock ||
      directVariable(LockEnd->getSubExpr()) != Lock ||
      directVariable(Begin->getArg(1)) != &Object)
    return nullptr;

  Operations.insert(Init);
  Operations.insert(Begin);
  Operations.insert(End);
  Operations.insert(LockBegin);
  Operations.insert(LockEnd);
  return Items[2];
}

static bool returnsNegativeOne(const Stmt *Item) {
  const auto *Result = returnedValue(Item);
  const auto *Minus = Result ? dyn_cast<UnaryOperator>(Result->IgnoreParenImpCasts()) : nullptr;
  return Minus && Minus->getOpcode() == UO_Minus && isInteger(Minus->getSubExpr(), 1);
}

static const CallExpr *booleanIdentity(const Stmt *Item, const ParmVarDecl *Input, bool Value,
                                       const ASTContext &Ctx) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Check = directCall(simpleGuardCondition(Guard));
  const auto *Result = Guard ? returnedValue(Guard->getThen()) : nullptr;
  if (!Result || !Check || !fromCPython(*Check, Ctx, "boolobject.h") || Check->getNumArgs() != 1 ||
      Check->getDirectCallee()->getName() != (Value ? "Py_IsTrue" : "Py_IsFalse") ||
      directVariable(Check->getArg(0)) != Input ||
      !Ctx.hasSameType(Check->getType(), Ctx.IntTy) || !isInteger(Result, Value))
    return nullptr;
  return Check;
}

static bool proveExactBoolean(const FunctionDecl &Fn, const CompoundStmt &Body,
                             llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  if (Fn.getNumParams() != 1 || Body.size() != 5 || !Ctx.hasSameType(Fn.getReturnType(), Ctx.IntTy))
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Guard = dyn_cast<IfStmt>(Items[1]);
  const auto *Missing = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  if (!Attached || !isCPythonPointer(Input->getType(), Ctx.getSourceManager(), "_object") ||
      !Missing || Missing->getOpcode() != BO_EQ || directVariable(Missing->getLHS()) != Input ||
      !isNullLiteral(Missing->getRHS()) || !returnsNegativeOne(Guard->getThen()) ||
      !returnsNegativeOne(Items[4]))
    return false;
  const auto *True = booleanIdentity(Items[2], Input, true, Ctx);
  const auto *False = booleanIdentity(Items[3], Input, false, Ctx);
  if (!True || !False)
    return false;
  Operations.insert(Attached);
  Operations.insert(True);
  Operations.insert(False);
  return true;
}

static bool proveWriteBoolean(const FunctionDecl &Fn, const CompoundStmt &Body,
                              llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  if (Fn.getNumParams() != 1 || Body.size() != 2 || !Ctx.hasSameType(Fn.getParamDecl(0)->getType(), Ctx.BoolTy))
    return false;
  const auto *Attached = attachmentCheck(Body.body_front(), Ctx);
  const auto *Claim = directCall(returnedValue(Body.body_back()));
  if (!Attached || !Claim || operation(Claim, Ctx) != Operation::Scalar ||
      Claim->getDirectCallee()->getName() != "PyBool_FromLong" ||
      directVariable(Claim->getArg(0)) != Fn.getParamDecl(0) ||
      !Ctx.hasSameType(Claim->getType(), Fn.getReturnType()))
    return false;
  Operations.insert(Attached);
  Operations.insert(Claim);
  return true;
}

static const DeclRefExpr *staticAddressCapsuleName(const Expr *Input, const ASTContext &Ctx) {
  const auto *Reference = dyn_cast<DeclRefExpr>(Input->IgnoreParenImpCasts());
  const auto *Name = Reference ? dyn_cast<VarDecl>(Reference->getDecl()) : nullptr;
  const auto *Array = Name ? Ctx.getAsConstantArrayType(Name->getType()) : nullptr;
  const auto *Init = Name ? Name->getAnyInitializer() : nullptr;
  const auto *Literal = Init ? dyn_cast<StringLiteral>(Init->IgnoreParenImpCasts()) : nullptr;
  if (!Name || !Name->hasGlobalStorage() || !Name->isConstexpr() || !Array ||
      !Ctx.hasSameType(Array->getElementType(), Ctx.CharTy.withConst()) ||
      !Literal || !Literal->isOrdinary() || Literal->getString() != "nb_handle")
    return nullptr;
  return Reference;
}

static bool proveNoneReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                               llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 0 || Body.size() != 2 || !isCPythonPointer(Fn.getReturnType(), Ctx.getSourceManager(), "_object"))
    return false;
  const auto *Attached = attachmentCheck(Body.body_front(), Ctx);
  const auto *Claim = directCall(returnedValue(Body.body_back()));
  if (!Attached || !Claim || Claim->getNumArgs() != 1 ||
      !isCPythonPointer(Claim->getType(), SM, "_object"))
    return false;
  if (operation(Claim, Ctx) == Operation::Retain) {
    const auto *Address = addressExpression(Claim->getArg(0));
    const auto *Singleton = Address ? directVariable(Address->getSubExpr()) : nullptr;
    if (!Singleton || !Singleton->getIdentifier() || Singleton->getName() != "_Py_NoneStruct" ||
        !Singleton->hasExternalStorage() || !llvm::all_of(Singleton->redecls(), [&](const VarDecl *Decl) {
          return inCPythonHeaders(SM, Decl->getLocation(), "object.h");
        }))
      return false;
    Operations.insert(Address);
    Operations.insert(Address->getSubExpr()->IgnoreParenImpCasts());
  } else if (!fromCPython(*Claim, Ctx, "object.h") || Claim->getDirectCallee()->getName() != "Py_GetConstant" ||
             !isInteger(Claim->getArg(0), 0)) {
    return false;
  }
  Operations.insert(Attached);
  Operations.insert(Claim);
  return true;
}

static bool proveWriteAddressCapsule(const FunctionDecl &Fn, const CompoundStmt &Body,
                                     llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  if (Fn.getNumParams() != 1 || Body.size() != 3 || !isCPythonPointer(Fn.getReturnType(), Ctx.getSourceManager(), "_object"))
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Guard = dyn_cast<IfStmt>(Items[1]);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  const auto *Empty = Guard ? directCall(returnedValue(Guard->getThen())) : nullptr;
  const auto *EmptyCallee = Empty ? Empty->getDirectCallee() : nullptr;
  const auto *Claim = directCall(returnedValue(Items[2]));
  if (!Attached || !Ctx.hasSameType(Input->getType(), Ctx.VoidPtrTy) || !Test ||
      Test->getOpcode() != BO_EQ || directVariable(Test->getLHS()) != Input || !isNullLiteral(Test->getRHS()) ||
      !EmptyCallee || Empty->getNumArgs() != 0 || adapterKind(*EmptyCallee) != AdapterKind::NoneReference ||
      !Ctx.hasSameType(Empty->getType(), Fn.getReturnType()) || !hasProvenCPythonAdapter(*EmptyCallee) ||
      !Claim || !fromCPython(*Claim, Ctx, "pycapsule.h") || Claim->getDirectCallee()->getName() != "PyCapsule_New" ||
      Claim->getNumArgs() != 3 || directVariable(Claim->getArg(0)) != Input || !isNullLiteral(Claim->getArg(2)) ||
      !isCPythonPointer(Claim->getType(), Ctx.getSourceManager(), "_object"))
    return false;
  const auto *Name = staticAddressCapsuleName(Claim->getArg(1), Ctx);
  if (!Name)
    return false;
  // The result owns a Python reference. The payload is a caller-provided
  // address with no destructor; its storage ownership is not transferred.
  Operations.insert(Attached);
  Operations.insert(Empty);
  Operations.insert(Claim);
  Operations.insert(Name);
  return true;
}

static bool returnsTrue(const Stmt *Item) {
  const auto *Result = returnedValue(Item);
  const auto *True = Result ? dyn_cast<CXXBoolLiteralExpr>(Result->IgnoreParenImpCasts()) : nullptr;
  return True && True->getValue();
}

static const CallExpr *capsuleNoneGuard(const Stmt *Item, const FunctionDecl &Fn, const ASTContext &Ctx) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  const auto *Block = Guard ? dyn_cast<CompoundStmt>(Guard->getThen()) : nullptr;
  const auto *Set = Block && Block->size() == 2 ? dyn_cast<BinaryOperator>(Block->body_front()) : nullptr;
  if (!Test || Test->getOpcode() != BO_LAnd || directVariable(Test->getLHS()) != Fn.getParamDecl(2) ||
      !Set || Set->getOpcode() != BO_Assign || directVariable(Set->getLHS()) != Fn.getParamDecl(1) ||
      !isNullLiteral(Set->getRHS()) || !returnsTrue(Block->body_back()))
    return nullptr;
  const auto *Check = directCall(Test->getRHS());
  return Check && fromCPython(*Check, Ctx, "object.h") && Check->getDirectCallee()->getName() == "Py_IsNone" &&
                 Check->getNumArgs() == 1 && directVariable(Check->getArg(0)) == Fn.getParamDecl(0) ? Check : nullptr;
}

static bool proveReadAddressCapsule(const FunctionDecl &Fn, const CompoundStmt &Body,
                                    llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  if (Fn.getNumParams() != 3 || (Body.size() != 8 && Body.size() != 9) ||
      !Ctx.hasSameType(Fn.getReturnType(), Ctx.BoolTy) ||
      !Ctx.hasSameType(Fn.getParamDecl(1)->getType(), Ctx.getLValueReferenceType(Ctx.VoidPtrTy)) ||
      !Ctx.hasSameType(Fn.getParamDecl(2)->getType(), Ctx.BoolTy))
    return false;
  const auto Items = Body.body_begin();
  const auto *Input = Fn.getParamDecl(0);
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *None = capsuleNoneGuard(Items[2], Fn, Ctx);
  if (!Attached || !None || !isCPythonPointer(Input->getType(), Ctx.getSourceManager(), "_object") ||
      !returnsFalseOnNull(Items[1], Input))
    return false;
  llvm::SmallPtrSet<const Expr *, 16> Verified;
  const auto *Capture = Input->getAttr<LifetimeCaptureByAttr>();
  if (!Capture || Capture->params_size() != 1 || Capture->params_begin()[0] != 1)
    return false;
  const auto *Payload = localVariable(Items[3]);
  if (!Payload || !Ctx.hasSameType(Payload->getType(), Ctx.VoidPtrTy) ||
      !isNullLiteral(Payload->getInit()))
    return false;
  const Stmt *Access = nullptr;
  if (Body.size() == 9 && provesLegacyPythonVersion(Items[4], Ctx))
    Access = Items[5];
  if (Body.size() == 8)
    if (const auto *Block = dyn_cast<CompoundStmt>(Items[4]))
      Access = protectedCPythonAccess(*Block, *Input, Ctx, Verified);
  const auto *Read = dyn_cast_or_null<BinaryOperator>(Access);
  const auto *Choice = Read ? dyn_cast<ConditionalOperator>(Read->getRHS()->IgnoreParenImpCasts()) : nullptr;
  if (!Read || Read->getOpcode() != BO_Assign || directVariable(Read->getLHS()) != Payload ||
      !Choice || !isNullLiteral(Choice->getFalseExpr()))
    return false;
  const auto *Check = directCall(Choice->getCond());
  const auto *Lookup = directCall(Choice->getTrueExpr());
  if (!Check || !Lookup || !fromCPython(*Check, Ctx, "pycapsule.h") || !fromCPython(*Lookup, Ctx, "pycapsule.h") ||
      Check->getDirectCallee()->getName() != "PyCapsule_IsValid" || Check->getNumArgs() != 2 ||
      Lookup->getDirectCallee()->getName() != "PyCapsule_GetPointer" || Lookup->getNumArgs() != 2 ||
      !Ctx.hasSameType(Lookup->getType(), Ctx.VoidPtrTy) ||
      directVariable(Check->getArg(0)) != Input || directVariable(Lookup->getArg(0)) != Input)
    return false;
  const auto *CheckName = staticAddressCapsuleName(Check->getArg(1), Ctx);
  const auto *LookupName = staticAddressCapsuleName(Lookup->getArg(1), Ctx);
  const auto *Set = dyn_cast<BinaryOperator>(Items[Body.size() - 2]);
  if (!CheckName || !LookupName || CheckName->getDecl() != LookupName->getDecl() ||
      !returnsFalseOnNull(Items[Body.size() - 3], Payload) || !Set || Set->getOpcode() != BO_Assign ||
      directVariable(Set->getLHS()) != Fn.getParamDecl(1) || directVariable(Set->getRHS()) != Payload ||
      !returnsTrue(Body.body_back()))
    return false;
  // These operations validate the capsule container; they do not establish
  // the provenance, size or lifetime of its opaque payload.
  Operations.insert(Verified.begin(), Verified.end());
  Operations.insert(Attached);
  Operations.insert(None);
  Operations.insert(Check);
  Operations.insert(Lookup);
  Operations.insert(CheckName);
  Operations.insert(LookupName);
  return true;
}

static bool proveExactBytesGuard(const Stmt *Item, const VarDecl &Object,
                                  const ASTContext &Ctx,
                                  llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Policy = dyn_cast<IfStmt>(Item);
  if (!Policy || !Policy->isConstexpr() || Policy->getInit() ||
      Policy->getConditionVariable() || Policy->getElse())
    return false;
  bool Exact = false;
  if (!Policy->getCond()->EvaluateAsBooleanCondition(Exact, Ctx))
    return false;
  if (!Exact)
    return true;

  const auto *Block = dyn_cast<CompoundStmt>(Policy->getThen());
  const auto *Guard = Block && Block->size() == 1 ? dyn_cast<IfStmt>(Block->body_front()) : nullptr;
  const auto *FailureExpr = Guard ? dyn_cast<Expr>(Guard->getThen()) : nullptr;
  const auto *Failure = FailureExpr ? dyn_cast<CXXThrowExpr>(FailureExpr->IgnoreImplicit()) : nullptr;
  return Failure && Failure->getSubExpr() &&
         proveExactBuiltinType(negatedOperand(simpleGuardCondition(Guard)), &Object,
                               "PyBytes_Type", "bytesobject.h", Ctx, Operations);
}

static bool returnsEmptyViewOnComparison(const Stmt *Item, const VarDecl *Data, const CXXRecordDecl &View,
                                         BinaryOperatorKind Comparison) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  const auto *Result = Guard ? returnedValue(Guard->getThen()) : nullptr;
  const auto *Empty = Result ? dyn_cast<CXXConstructExpr>(Result->IgnoreImplicit()) : nullptr;
  return Test && Test->getOpcode() == Comparison && directVariable(Test->getLHS()) == Data &&
         (Comparison == BO_EQ ? isNullLiteral(Test->getRHS()) : isInteger(Test->getRHS(), 0)) &&
         Empty && Empty->getNumArgs() == 0 &&
         Empty->getConstructor()->getParent()->getCanonicalDecl() == View.getCanonicalDecl();
}

static bool returnsEmptyViewOnNull(const Stmt *Item, const VarDecl *Data, const CXXRecordDecl &View) {
  return returnsEmptyViewOnComparison(Item, Data, View, BO_EQ);
}

static bool assignsBoolean(const Stmt *Item, const ParmVarDecl *Parameter, bool Expected) {
  const auto *Assign = dyn_cast<BinaryOperator>(Item);
  const auto *Value = Assign ? dyn_cast<CXXBoolLiteralExpr>(Assign->getRHS()->IgnoreParenImpCasts()) : nullptr;
  return Assign && Assign->getOpcode() == BO_Assign && directVariable(Assign->getLHS()) == Parameter &&
         Value && Value->getValue() == Expected;
}

static const CallExpr *proveUTF8View(const FunctionDecl &Fn, const CompoundStmt &Body,
                                    llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 2 || Body.size() != 8 ||
      !Ctx.hasSameType(Fn.getParamDecl(1)->getType(), Ctx.getLValueReferenceType(Ctx.BoolTy)))
    return nullptr;
  const auto *Input = Fn.getParamDecl(0);
  const auto *View = systemStdType(Fn.getReturnType(), "basic_string_view", SM);
  if (!View || !Input->hasAttr<LifetimeBoundAttr>() || !isCPythonPointer(Input->getType(), SM, "_object") ||
      View->getTemplateArgs().size() != 2 || View->getTemplateArgs()[0].getKind() != TemplateArgument::Type ||
      View->getTemplateArgs()[1].getKind() != TemplateArgument::Type ||
      !Ctx.hasSameType(View->getTemplateArgs()[0].getAsType(), Ctx.CharTy) ||
      !isStandardCharTraits(View->getTemplateArgs()[1].getAsType(), Ctx))
    return nullptr;
  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Length = localVariable(Items[3]);
  const auto *Data = localConstant(Items[4]);
  const auto *Read = Data ? directCall(Data->getInit()) : nullptr;
  if (!Attached || !returnsEmptyViewOnNull(Items[2], Input, *View) || !Length || !Length->getInit() ||
      !isInteger(Length->getInit(), 0) || !Read || !fromCPython(*Read, Ctx, "unicodeobject.h") ||
      Read->getDirectCallee()->getName() != "PyUnicode_AsUTF8AndSize" || Read->getNumArgs() != 2 ||
      !Ctx.hasSameType(Read->getType(), Ctx.getPointerType(Ctx.CharTy.withConst())) ||
      directVariable(Read->getArg(0)) != Input || !returnsEmptyViewOnNull(Items[5], Data, *View))
    return nullptr;
  if (!assignsBoolean(Items[1], Fn.getParamDecl(1), false) ||
      !assignsBoolean(Items[6], Fn.getParamDecl(1), true))
    return nullptr;
  const auto *LengthAddress = addressExpression(Read->getArg(1));
  if (!LengthAddress || directVariable(LengthAddress->getSubExpr()) != Length ||
      !Length->getType()->isSignedIntegerType() || Length->getType().hasQualifiers() ||
      Ctx.getIntWidth(Length->getType()) > Ctx.getIntWidth(Ctx.getSizeType()))
    return nullptr;
  const Expr *Result = returnedValue(Body.body_back());
  const auto *MakeView = Result ? dyn_cast<CXXConstructExpr>(Result->IgnoreImplicit()) : nullptr;
  if (!MakeView || MakeView->getNumArgs() != 2 ||
      MakeView->getConstructor()->getParent()->getCanonicalDecl() != View->getCanonicalDecl() ||
      directVariable(MakeView->getArg(0)) != Data)
    return nullptr;
  const auto *Cast = dyn_cast<CXXStaticCastExpr>(MakeView->getArg(1)->IgnoreParenImpCasts());
  if (!Cast || !Ctx.hasSameType(Cast->getType(), Ctx.getSizeType()) || directVariable(Cast->getSubExpr()) != Length)
    return nullptr;
  // The SDK's length is in bytes and is nonnegative on success. Its output
  // slot is not the lifetime owner; the view exclusively borrows the input.
  Operations.insert(Attached);
  Operations.insert(LengthAddress);
  Operations.insert(Read);
  Operations.insert(MakeView);
  Operations.insert(Cast);
  return Read;
}

static const CallExpr *proveUTF8CString(const FunctionDecl &Fn, const CompoundStmt &Body,
                                         llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  if (Fn.getNumParams() != 1 || Body.size() != 3 ||
      !Ctx.hasSameType(Fn.getReturnType(), Ctx.getPointerType(Ctx.CharTy.withConst())))
    return nullptr;
  const auto *Input = Fn.getParamDecl(0);
  // This SDK function returns the internal UTF-8 cache. Require the adapter
  // to expose the input lifetime even when raw-pointer inference is enabled.
  const auto *Lifetime = Input->getAttr<LifetimeBoundAttr>();
  if (!Lifetime || Lifetime->isImplicit() || !isCPythonPointer(Input->getType(), Ctx.getSourceManager(), "_object"))
    return nullptr;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Guard = dyn_cast<IfStmt>(Items[1]);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  const auto *Read = directCall(returnedValue(Items[2]));
  if (!Attached || !Test || Test->getOpcode() != BO_EQ || directVariable(Test->getLHS()) != Input ||
      !isNullLiteral(Test->getRHS()) || !isNullLiteral(returnedValue(Guard->getThen())) ||
      !Read || !fromCPython(*Read, Ctx, "unicodeobject.h") ||
      Read->getDirectCallee()->getName() != "PyUnicode_AsUTF8AndSize" || Read->getNumArgs() != 2 ||
      !Ctx.hasSameType(Read->getType(), Fn.getReturnType()) || directVariable(Read->getArg(0)) != Input ||
      !isNullLiteral(Read->getArg(1)))
    return nullptr;
  Operations.insert(Attached);
  Operations.insert(Read);
  return Read;
}

bool provesUTF8BufferBorrow(const FunctionDecl &Function, const CallExpr &Call) {
  const auto Kind = adapterKind(Function);
  if (Kind != AdapterKind::UTF8View && Kind != AdapterKind::UTF8CString)
    return false;
  const auto *Callee = Call.getDirectCallee();
  if (!Callee || !Callee->getIdentifier() || Callee->getName() != "PyUnicode_AsUTF8AndSize")
    return false;
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  llvm::SmallPtrSet<const Expr *, 8> Operations;
  return Body && (Kind == AdapterKind::UTF8View ? proveUTF8View(Function, *Body, Operations)
                                                : proveUTF8CString(Function, *Body, Operations)) == &Call;
}

static bool proveBytesView(const FunctionDecl &Fn, const CompoundStmt &Body,
                            llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  const unsigned Params = Fn.getNumParams();
  if (Params != 1 && Params != 2)
    return false;
  const unsigned FirstOutput = Params == 2 ? 4 : 3;
  const auto *Owner = Fn.getParamDecl(0);
  const auto *Reference = Owner->getType()->getAs<LValueReferenceType>();
  const auto *Record = Reference ? Reference->getPointeeType()->getAsCXXRecordDecl() : nullptr;
  const auto *Definition = Record ? Record->getDefinition() : nullptr;
  const auto *View = systemStdType(Fn.getReturnType(), "basic_string_view", SM);
  if (!Definition || Definition->isUnion() || Definition->getNumBases() || Definition->field_empty() ||
      std::next(Definition->field_begin()) != Definition->field_end() ||
      !Reference->getPointeeType().isConstQualified() || Reference->getPointeeType().isVolatileQualified() ||
      !Owner->hasAttr<LifetimeBoundAttr>() || !View || View->getTemplateArgs().size() != 2 ||
      View->getTemplateArgs()[0].getKind() != TemplateArgument::Type ||
      View->getTemplateArgs()[1].getKind() != TemplateArgument::Type ||
      !Ctx.hasSameType(View->getTemplateArgs()[0].getAsType(), Ctx.CharTy) ||
      !isStandardCharTraits(View->getTemplateArgs()[1].getAsType(), Ctx))
    return false;

  const bool DirectOwner = isProvenOwner(*Record);
  const auto *Valid = DirectOwner && Params == 2 ? Fn.getParamDecl(1) : nullptr;
  if (Valid && !Ctx.hasSameType(Valid->getType(), Ctx.getLValueReferenceType(Ctx.BoolTy)))
    return false;
  const unsigned BaseSize = FirstOutput + (DirectOwner ? 8 : 6) + (Valid ? 1 : 0);
  if (Body.size() != BaseSize && Body.size() != BaseSize + 1)
    return false;

  auto Items = Body.body_begin();
  const unsigned OwnerReadIndex = Valid ? 2 : 1;
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Object = localConstant(Items[OwnerReadIndex]);
  const auto *ReadObject = Object && !DirectOwner ? checkedCarrierRead(*Object, *Owner, *Record) : nullptr;
  if (Object && DirectOwner) {
    const auto *Get = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Object->getInit()));
    const auto *Method = Get ? Get->getMethodDecl() : nullptr;
    const auto *Storage = ownerField(*Record);
    if (Method && Storage && Method->getParent()->getCanonicalDecl() == Record->getCanonicalDecl() &&
        Get->getNumArgs() == 0 && directVariable(Get->getImplicitObjectArgument()) == Owner &&
        ownerMethod(*Method, Storage->getType()) == OwnerMethod::Get)
      ReadObject = Get;
  }
  const auto *Data = localVariable(Items[FirstOutput]);
  const auto *Length = localVariable(Items[FirstOutput + 1]);
  const auto *Status = localVariable(Items[FirstOutput + 2]);
  const auto *NullGuard = Items[OwnerReadIndex + 1];
  if (!Attached || !ReadObject || (Valid && !assignsBoolean(Items[1], Valid, false)) ||
      !(DirectOwner ? returnsEmptyViewOnNull(NullGuard, Object, *View) : nullClaimThrows(NullGuard, Object)) ||
      !Data || !Ctx.hasSameType(Data->getType(), Ctx.getPointerType(Ctx.CharTy)) || !isNullLiteral(Data->getInit()) ||
      !Length || !Length->getInit() || !isInteger(Length->getInit(), 0) ||
      !Length->getType()->isSignedIntegerType() || Length->getType().hasQualifiers() ||
      Ctx.getIntWidth(Length->getType()) > Ctx.getIntWidth(Ctx.getSizeType()) ||
      !Status || !Ctx.hasSameType(Status->getType(), Ctx.IntTy))
    return false;

  const Stmt *Access = nullptr;
  llvm::SmallPtrSet<const Expr *, 8> Verified;
  if (Params == 2 && !DirectOwner && !proveExactBytesGuard(Items[3], *Object, Ctx, Verified))
    return false;
  const unsigned ReadIndex = FirstOutput + 3;
  if (Body.size() == BaseSize + 1 && provesLegacyPythonVersion(Items[ReadIndex], Ctx))
    Access = Items[ReadIndex + 1];
  else if (Body.size() == BaseSize)
    if (const auto *Block = dyn_cast<CompoundStmt>(Items[ReadIndex]))
      Access = protectedCPythonAccess(*Block, *Object, Ctx, Verified);
  const auto *Assign = dyn_cast_or_null<BinaryOperator>(Access);
  const auto *API = Assign ? directCall(Assign->getRHS()) : nullptr;
  if (!Assign || Assign->getOpcode() != BO_Assign || directVariable(Assign->getLHS()) != Status ||
      !API || !fromCPython(*API, Ctx, "bytesobject.h") ||
      API->getDirectCallee()->getName() != "PyBytes_AsStringAndSize" || API->getNumArgs() != 3 ||
      !Ctx.hasSameType(API->getType(), Ctx.IntTy) || directVariable(API->getArg(0)) != Object)
    return false;
  const auto *DataAddress = addressExpression(API->getArg(1));
  const auto *LengthAddress = addressExpression(API->getArg(2));
  if (!DataAddress || !LengthAddress || directVariable(DataAddress->getSubExpr()) != Data ||
      directVariable(LengthAddress->getSubExpr()) != Length)
    return false;
  if (DirectOwner) {
    const unsigned Success = Body.size() - (Valid ? 2 : 1);
    if (!returnsEmptyViewOnComparison(Items[Success - 3], Status, *View, BO_LT) ||
        !returnsEmptyViewOnNull(Items[Success - 2], Data, *View) ||
        !returnsEmptyViewOnComparison(Items[Success - 1], Length, *View, BO_LT) ||
        (Valid && !assignsBoolean(Items[Success], Valid, true)))
      return false;
  } else {
    const auto *Guard = dyn_cast<IfStmt>(Items[Body.size() - 2]);
    const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
    const auto *FailureExpr = Guard ? dyn_cast<Expr>(Guard->getThen()) : nullptr;
    const auto *Failure = FailureExpr ? dyn_cast<CXXThrowExpr>(FailureExpr->IgnoreImplicit()) : nullptr;
    if (!Test || Test->getOpcode() != BO_LT || directVariable(Test->getLHS()) != Status ||
        !isInteger(Test->getRHS(), 0) || !Failure || !Failure->getSubExpr())
      return false;
  }

  const Expr *Result = returnedValue(Body.body_back());
  const auto *MakeView = Result ? dyn_cast<CXXConstructExpr>(Result->IgnoreImplicit()) : nullptr;
  if (!MakeView || MakeView->getNumArgs() != 2 ||
      MakeView->getConstructor()->getParent()->getCanonicalDecl() != View->getCanonicalDecl() ||
      directVariable(MakeView->getArg(0)) != Data)
    return false;
  const auto *Cast = dyn_cast<CXXStaticCastExpr>(MakeView->getArg(1)->IgnoreParenImpCasts());
  if (!Cast || !Ctx.hasSameType(Cast->getType(), Ctx.getSizeType()) || directVariable(Cast->getSubExpr()) != Length)
    return false;

  // On success the view is exactly the SDK buffer and length from the same
  // owner. Callers still bind its lifetime to the owner argument.
  Operations.insert(Verified.begin(), Verified.end());
  Operations.insert(Attached);
  Operations.insert(ReadObject);
  Operations.insert(DataAddress);
  Operations.insert(LengthAddress);
  Operations.insert(API);
  Operations.insert(MakeView);
  Operations.insert(Cast);
  return true;
}

class AttachedLiteralErrors : public RecursiveASTVisitor<AttachedLiteralErrors> {
  const ASTContext &Ctx;
  llvm::SmallPtrSetImpl<const Expr *> &Operations;

public:
  AttachedLiteralErrors(const ASTContext &Ctx,
                        llvm::SmallPtrSetImpl<const Expr *> &Operations)
      : Ctx(Ctx), Operations(Operations) {}

  bool TraverseLambdaExpr(LambdaExpr *) { return true; }

  bool VisitCompoundStmt(CompoundStmt *Body) {
    for (auto Item = Body->body_begin(), End = Body->body_end(); Item != End; ++Item) {
      if (Item + 1 == End)
        break;
      const auto *Attached = attachmentCheck(*Item, Ctx);
      if (!Attached)
        continue;
      const auto *Set = directCall(*(Item + 1));
      if (!Set || !fromCPython(*Set, Ctx, "pyerrors.h") ||
          Set->getDirectCallee()->getName() != "PyErr_SetString" ||
          Set->getNumArgs() != 2 || !Set->getType()->isVoidType() ||
          !Ctx.hasSameType(Set->getArg(1)->getType(),
                           Ctx.getPointerType(Ctx.CharTy.withConst())))
        continue;
      const auto *Message = dyn_cast<StringLiteral>(Set->getArg(1)->IgnoreParenImpCasts());
      const auto *Exception = builtinException(Set->getArg(0), Ctx);
      // Neither argument can evaluate arbitrary code between the attachment
      // check and the SDK call. CPython copies the terminated message.
      if (!Message || !Message->isOrdinary() || !Exception)
        continue;
      Operations.insert(Attached);
      Operations.insert(Set);
      Operations.insert(Exception);
    }
    return true;
  }
};

// PyModule_AddObjectRef installs its own claim on success. A const owner
// lends its value to this call while keeping the original claim on both edges.
static bool proveModuleMember(const FunctionDecl &Fn, const CompoundStmt &Body, bool Named,
                              llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  ASTContext &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != (Named ? 3 : 2) || !Ctx.hasSameType(Fn.getReturnType(), Ctx.IntTy) ||
      Body.size() != 3)
    return false;
  const auto *Module = Fn.getParamDecl(0);
  const auto *Owner = Fn.getParamDecl(Named ? 2 : 1);
  QualType OwnerReference = Owner->getType();
  QualType OwnerType = OwnerReference.getNonReferenceType();
  const auto *Record = OwnerType->getAsCXXRecordDecl();
  if (!isCPythonPointer(Module->getType(), SM, "_object") ||
      !OwnerReference->isLValueReferenceType() || !OwnerType.isConstQualified() ||
      OwnerType.isVolatileQualified() || !Record || !isProvenOwner(*Record))
    return false;
  const auto *Attached = attachmentCheck(Body.body_front(), Ctx);
  const auto *Guard = dyn_cast<IfStmt>(Body.body_begin()[1]);
  if (!Attached || !Guard || Guard->getInit() || Guard->getConditionVariable() ||
      Guard->getElse() || Guard->isConstexpr() || Guard->isConsteval())
    return false;
  const auto *Test = dyn_cast<BinaryOperator>(Guard->getCond()->IgnoreParenImpCasts());
  const auto *Failure = returnedValue(Guard->getThen());
  const auto *Minus = Failure ? dyn_cast<UnaryOperator>(Failure->IgnoreParenImpCasts()) : nullptr;
  if (!Test || Test->getOpcode() != BO_EQ || directVariable(Test->getLHS()) != Module ||
      !isNullLiteral(Test->getRHS()) || !Minus || Minus->getOpcode() != UO_Minus ||
      !isInteger(Minus->getSubExpr(), 1))
    return false;
  const auto *Add = directCall(returnedValue(Body.body_back()));
  if (!Add || !fromCPython(*Add, Ctx, "modsupport.h") || Add->getNumArgs() != 3 ||
      Add->getDirectCallee()->getName() != "PyModule_AddObjectRef" ||
      directVariable(Add->getArg(0)) != Module)
    return false;
  const auto *API = Add->getDirectCallee();
  if (!Ctx.hasSameType(API->getReturnType(), Ctx.IntTy) ||
      !isCPythonPointer(API->getParamDecl(0)->getType(), SM, "_object") ||
      !Ctx.hasSameType(API->getParamDecl(1)->getType(), Ctx.getPointerType(Ctx.CharTy.withConst())) ||
      !isCPythonPointer(API->getParamDecl(2)->getType(), SM, "_object"))
    return false;
  if (Named) {
    const auto *Name = checkedCString(Add->getArg(1), Fn.getParamDecl(1), Ctx);
    if (!Name)
      return false;
    Operations.insert(Name);
  } else {
    const auto *Name = dyn_cast<StringLiteral>(Add->getArg(1)->IgnoreParenImpCasts());
    if (!Name || !Name->isOrdinary())
      return false;
  }
  const auto *Get = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Add->getArg(2)));
  const auto *Method = Get ? Get->getMethodDecl() : nullptr;
  if (!Method ||
      Method->getParent()->getCanonicalDecl() != Record->getCanonicalDecl() ||
      !Method->getIdentifier() || Method->getName() != "get" || Get->getNumArgs() ||
      directVariable(Get->getImplicitObjectArgument()) != Owner)
    return false;
  Operations.insert(Attached);
  Operations.insert(Get);
  Operations.insert(Add);
  return true;
}

static bool returnsRegistrationFailure(const Stmt *Item, const ASTContext &Ctx) {
  if (const auto *Block = dyn_cast_or_null<CompoundStmt>(Item))
    Item = Block->size() == 1 ? Block->body_front() : nullptr;
  const auto *Value = Item ? returnedValue(Item) : nullptr;
  const auto Number = Value ? Value->getIntegerConstantExpr(Ctx) : std::nullopt;
  return Number && Number->isSigned() && Number->isAllOnes();
}

static const CXXConstructExpr *exportClaimConstruction(const VarDecl *Variable,
                                                       const CXXRecordDecl *Owner,
                                                       QualType Claim) {
  const auto *Init = Variable && Variable->getInit()
                         ? dyn_cast<CXXConstructExpr>(Variable->getInit()->IgnoreImplicit())
                         : nullptr;
  return Init && Init->getNumArgs() == 1 && Init->getType()->getAsCXXRecordDecl() == Owner &&
                 ownerMethod(*Init->getConstructor(), Claim) == OwnerMethod::Adopt
             ? Init : nullptr;
}

static const CXXMemberCallExpr *exportClaimGuard(const Stmt *Item, const VarDecl *Variable,
                                                const CXXRecordDecl *Owner, QualType Claim,
                                                const ASTContext &Ctx) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  if (!Test || Test->getOpcode() != BO_EQ || !isNullLiteral(Test->getRHS()) ||
      !returnsRegistrationFailure(Guard->getThen(), Ctx))
    return nullptr;
  return readOwnedReference(Test->getLHS(), Variable, Owner, Claim);
}

static bool provePublishExportNames(const FunctionDecl &Fn, const CompoundStmt &Body,
                                    llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const SourceManager &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 2 || Body.size() != 8 || !Ctx.hasSameType(Fn.getReturnType(), Ctx.IntTy))
    return false;
  const auto *Module = Fn.getParamDecl(0);
  const auto *Names = Fn.getParamDecl(1);
  const auto Claim = Module->getType();
  const auto *Span = systemStdType(Names->getType(), "span", SM);
  const auto *Container = Span ? Span : systemStdType(Names->getType(), "initializer_list", SM);
  if (!isCPythonPointer(Claim, SM, "_object") || !Container ||
      Container->getTemplateArgs().size() != (Span ? 2 : 1) ||
      Container->getTemplateArgs()[0].getKind() != TemplateArgument::Type)
    return false;
  const auto Input = Container->getTemplateArgs()[0].getAsType();
  if (Span && (!Input.isConstQualified() || Input.isVolatileQualified() || Input.isRestrictQualified() ||
               Container->getTemplateArgs()[1].getKind() != TemplateArgument::Integral ||
               !Container->getTemplateArgs()[1].getAsIntegral().isAllOnes()))
    return false;
  const auto Element = Input.getUnqualifiedType();

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Count = localConstant(Items[1]);
  const auto *Size = Count ? checkedBufferMember(Count->getInit(), Names, *Container, "size", SM) : nullptr;
  const auto *Limit = dyn_cast<IfStmt>(Items[2]);
  const auto *Compare = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Limit));
  const auto *Failure = Limit ? dyn_cast<CompoundStmt>(Limit->getThen()) : nullptr;
  const auto *Void = Failure && Failure->size() == 2 ? dyn_cast<CStyleCastExpr>(Failure->body_front()) : nullptr;
  const auto *MemoryError = Void && Void->getCastKind() == CK_ToVoid ? directCall(Void->getSubExpr()) : nullptr;
  const auto *ErrorHandler = MemoryError ? MemoryError->getDirectCallee() : nullptr;
  if (!Attached || !Size || !Ctx.hasSameType(Size->getType(), Ctx.getSizeType()) ||
      !Compare || Compare->getOpcode() != BO_GT || directVariable(Compare->getLHS()) != Count ||
      !ErrorHandler || adapterKind(*ErrorHandler) != AdapterKind::ErrorIndicator ||
      !hasProvenCPythonAdapter(*ErrorHandler) || !returnsRegistrationFailure(Failure->body_back(), Ctx))
    return false;

  const auto *Exports = localConstant(Items[3]);
  const auto *Owner = Exports ? Exports->getType()->getAsCXXRecordDecl() : nullptr;
  const auto *Init = Owner && isProvenOwner(*Owner) ? exportClaimConstruction(Exports, Owner, Claim) : nullptr;
  const auto *Allocate = Init ? directCall(Init->getArg(0)) : nullptr;
  if (!Allocate || !fromCPython(*Allocate, Ctx, "tupleobject.h") ||
      Allocate->getDirectCallee()->getName() != "PyTuple_New" || Allocate->getNumArgs() != 1 ||
      !Ctx.hasSameType(Allocate->getType(), Claim))
    return false;
  const auto *Length = dyn_cast<CXXStaticCastExpr>(Allocate->getArg(0)->IgnoreParenImpCasts());
  const auto Maximum = Compare->getRHS()->getIntegerConstantExpr(Ctx);
  if (!Length || !Length->getType()->isSignedIntegerType() ||
      directVariable(Length->getSubExpr()) != Count || !Maximum || Maximum->isNegative() ||
      Maximum->getActiveBits() >= Ctx.getIntWidth(Length->getType()))
    return false;
  const auto *TupleCheck = exportClaimGuard(Items[4], Exports, Owner, Claim, Ctx);
  const auto *Index = localVariable(Items[5]);
  if (!TupleCheck || !Index || !Ctx.hasSameType(Index->getType(), Length->getType()) ||
      !Index->getInit() || !isInteger(Index->getInit(), 0))
    return false;

  const auto *Loop = dyn_cast<CXXForRangeStmt>(Items[6]);
  const auto *Name = Loop && !Loop->getInit() && directVariable(Loop->getRangeInit()) == Names
                         ? Loop->getLoopVariable() : nullptr;
  const auto *LoopBody = Name ? dyn_cast<CompoundStmt>(Loop->getBody()) : nullptr;
  if (!Name || !Ctx.hasSameType(Name->getType(), Element.withConst()) || !LoopBody ||
      LoopBody->size() != 3)
    return false;
  const auto LoopItems = LoopBody->body_begin();
  const auto *Item = localVariable(LoopItems[0]);
  const auto *ItemInit = exportClaimConstruction(Item, Owner, Claim);
  const auto *Text = ItemInit ? directCall(ItemInit->getArg(0)) : nullptr;
  const auto *Writer = Text ? Text->getDirectCallee() : nullptr;
  const auto *TextCheck = exportClaimGuard(LoopItems[1], Item, Owner, Claim, Ctx);
  if (!Writer || adapterKind(*Writer) != AdapterKind::WriteUTF8 ||
      !hasProvenCPythonAdapter(*Writer) || Text->getNumArgs() != 1 || !TextCheck)
    return false;
  const Expr *NameArgument = Text->getArg(0)->IgnoreImplicit();
  if (const auto *Copy = dyn_cast<CXXConstructExpr>(NameArgument)) {
    if (Copy->getNumArgs() != 1 || !Copy->getConstructor()->isCopyConstructor() ||
        !Copy->getConstructor()->isDefaulted() || !Ctx.hasSameType(Copy->getType(), Element))
      return false;
    NameArgument = Copy->getArg(0);
  }
  if (directVariable(NameArgument) != Name)
    return false;

  const auto *SetGuard = dyn_cast<IfStmt>(LoopItems[2]);
  const auto *SetTest = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(SetGuard));
  const auto *Set = SetTest ? directCall(SetTest->getLHS()) : nullptr;
  if (!SetTest || SetTest->getOpcode() != BO_LT || !isInteger(SetTest->getRHS(), 0) ||
      !returnsRegistrationFailure(SetGuard->getThen(), Ctx) || !Set ||
      !fromCPython(*Set, Ctx, "tupleobject.h") ||
      Set->getDirectCallee()->getName() != "PyTuple_SetItem" || Set->getNumArgs() != 3)
    return false;
  const auto *Tuple = readOwnedReference(Set->getArg(0), Exports, Owner, Claim);
  const auto *Increment = dyn_cast<UnaryOperator>(Set->getArg(1)->IgnoreParenImpCasts());
  const auto *Release = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Set->getArg(2)));
  const auto *ReleaseMethod = Release ? Release->getMethodDecl() : nullptr;
  if (!Tuple || !Increment || Increment->getOpcode() != UO_PostInc ||
      directVariable(Increment->getSubExpr()) != Index || !ReleaseMethod ||
      ReleaseMethod->getParent()->getCanonicalDecl() != Owner->getCanonicalDecl() ||
      ownerMethod(*ReleaseMethod, Claim) != OwnerMethod::Release ||
      Release->getNumArgs() || directVariable(Release->getImplicitObjectArgument()) != Item)
    return false;

  const auto *Publish = directCall(returnedValue(Items[7]));
  const auto *Publisher = Publish ? Publish->getDirectCallee() : nullptr;
  if (!Publisher || adapterKind(*Publisher) != AdapterKind::ModuleMember ||
      !hasProvenCPythonAdapter(*Publisher) || Publish->getNumArgs() != 2 ||
      directVariable(Publish->getArg(0)) != Module || directVariable(Publish->getArg(1)) != Exports)
    return false;

  // The range's size bounds the index, and the tuple is local until every
  // entry has received its own Unicode reference. The setter consumes that
  // reference even when it fails, leaving the tuple owner to clean up.
  const Expr *Verified[] = {Attached, Size, MemoryError, Allocate, Init, TupleCheck, ItemInit,
                            Text, TextCheck, Tuple, Release, Set, Publish};
  Operations.insert(std::begin(Verified), std::end(Verified));
  return true;
}

struct NamedAttributeOwner {
  const VarDecl *Variable;
  const CXXRecordDecl *Record;
  const CXXConstructExpr *Construction;
  const CallExpr *Retain;
};

static std::optional<NamedAttributeOwner> proveNamedAttributeOwner(const Stmt *Statement,
                                                                   const ParmVarDecl *Input,
                                                                   Operation ExpectedRetain,
                                                                   const ASTContext &Ctx) {
  const auto *Owner = localConstant(Statement);
  const auto *Record = Owner ? Owner->getType()->getAsCXXRecordDecl() : nullptr;
  const QualType Claim = Input->getType();
  const auto *Construction = Record && isProvenOwner(*Record) ? exportClaimConstruction(Owner, Record, Claim) : nullptr;
  const auto *Retain = Construction ? directCall(Construction->getArg(0)) : nullptr;
  if (!Retain || operation(Retain, Ctx) != ExpectedRetain || directVariable(Retain->getArg(0)) != Input)
    return std::nullopt;
  return NamedAttributeOwner{Owner, Record, Construction, Retain};
}

static bool checkNamedAttributeGuard(const Stmt *Statement,
                                    const VarDecl *Receiver,
                                    const ParmVarDecl *Name,
                                    const ClassTemplateSpecializationDecl *NameSpan,
                                    bool Setter,
                                    const ASTContext &Ctx,
                                    llvm::SmallPtrSetImpl<const Expr *> &Operations,
                                    const ParmVarDecl *Value = nullptr) {
  const auto *Guard = dyn_cast<IfStmt>(Statement);
  if (!Guard)
    return false;
  const auto *Condition = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  const auto *Failure = dyn_cast<CompoundStmt>(Guard->getThen());
  const auto *Discard = Failure && Failure->size() == 2 ? dyn_cast<CStyleCastExpr>(Failure->body_front()) : nullptr;
  const auto *Error = Discard && Discard->getCastKind() == CK_ToVoid ? directCall(Discard->getSubExpr()) : nullptr;
  if (!Condition || !Error || !fromCPython(*Error, Ctx, "pyerrors.h") ||
      Error->getDirectCallee()->getName() != "PyErr_BadArgument" || Error->getNumArgs())
    return false;
  const auto *FailureResult = returnedValue(Failure->body_back());
  if (!FailureResult || (Setter ? !returnsRegistrationFailure(Failure->body_back(), Ctx)
                               : !isNullLiteral(FailureResult)))
    return false;

  const auto *NullReceiver = Condition;
  if (NameSpan) {
    if (Condition->getOpcode() != BO_LOr)
      return false;
    NullReceiver = dyn_cast<BinaryOperator>(Condition->getLHS()->IgnoreParenImpCasts());
    const auto *InvalidName = dyn_cast<BinaryOperator>(Condition->getRHS()->IgnoreParenImpCasts());
    if (Value) {
      if (!InvalidName || InvalidName->getOpcode() != BO_LOr)
        return false;
      const auto *NullValue = dyn_cast<BinaryOperator>(InvalidName->getLHS()->IgnoreParenImpCasts());
      if (!NullValue || NullValue->getOpcode() != BO_EQ || directVariable(NullValue->getLHS()) != Value ||
          !isNullLiteral(NullValue->getRHS()))
        return false;
      InvalidName = dyn_cast<BinaryOperator>(InvalidName->getRHS()->IgnoreParenImpCasts());
    }
    if (!InvalidName || InvalidName->getOpcode() != BO_LOr)
      return false;
    const auto &SM = Ctx.getSourceManager();
    const auto *Empty = checkedBufferMember(InvalidName->getLHS(), Name, *NameSpan, "empty", SM);
    const auto *Termination = dyn_cast<BinaryOperator>(InvalidName->getRHS()->IgnoreParenImpCasts());
    if (!Empty || !Termination || Termination->getOpcode() != BO_NE ||
        !isInteger(Termination->getRHS(), 0))
      return false;
    const auto *Back = checkedBufferMember(Termination->getLHS(), Name, *NameSpan, "back", SM);
    if (!Back)
      return false;
    Operations.insert(Empty);
    Operations.insert(Back);
  }
  if (!NullReceiver || NullReceiver->getOpcode() != BO_EQ ||
      directVariable(NullReceiver->getLHS()) != Receiver || !isNullLiteral(NullReceiver->getRHS()))
    return false;
  Operations.insert(Error);
  return true;
}

static const ClassTemplateSpecializationDecl *dynamicCStringSpan(const ParmVarDecl &Param) {
  const auto &Ctx = Param.getASTContext();
  const auto *Span = systemStdType(Param.getType(), "span", Ctx.getSourceManager());
  if (!Span)
    return nullptr;
  const auto &Args = Span->getTemplateArgs();
  return Args.size() == 2 && Args[0].getKind() == TemplateArgument::Type &&
                 Ctx.hasSameType(Args[0].getAsType(), Ctx.CharTy.withConst()) &&
                 Args[1].getKind() == TemplateArgument::Integral && Args[1].getAsIntegral().isAllOnes()
             ? Span : nullptr;
}

static bool proveNamedAttribute(const FunctionDecl &Fn, const CompoundStmt &Body, bool Setter,
                                llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != (Setter ? 3 : 2) || Body.size() != (Setter ? 5 : 4))
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto *Name = Fn.getParamDecl(1);
  const auto *Value = Setter ? Fn.getParamDecl(2) : nullptr;
  const QualType Claim = Input->getType();
  if (!isCPythonPointer(Claim, SM, "_object") ||
      (Setter ? !Ctx.hasSameType(Fn.getReturnType(), Ctx.IntTy) || !Ctx.hasSameType(Value->getType(), Claim)
              : !Ctx.hasSameType(Fn.getReturnType(), Claim)))
    return false;
  const auto *NameSpan = dynamicCStringSpan(*Name);
  if (!NameSpan && systemStdType(Name->getType(), "span", SM))
    return false;

  const auto Items = Body.body_begin();
  llvm::SmallPtrSet<const Expr *, 8> Verified;
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto Receiver = proveNamedAttributeOwner(Items[2], Input, Operation::Retain, Ctx);
  if (!Attached || !Receiver ||
      !checkNamedAttributeGuard(Items[1], Input, Name, NameSpan, Setter, Ctx, Verified))
    return false;
  const auto *Dispatch = directCall(returnedValue(Body.body_back()));
  if (!Dispatch || !fromCPython(*Dispatch, Ctx, "object.h") ||
      Dispatch->getDirectCallee()->getName() != (Setter ? "PyObject_SetAttrString" : "PyObject_GetAttrString") ||
      Dispatch->getNumArgs() != Fn.getNumParams())
    return false;
  const auto *ReadReceiver = readOwnedReference(Dispatch->getArg(0), Receiver->Variable, Receiver->Record, Claim);
  if (!ReadReceiver)
    return false;
  // A nonempty span passed the final-NUL test before its same data
  // pointer reaches CPython. The retained receiver and value remain live.
  const auto *CString = NameSpan
      ? checkedBufferMember(Dispatch->getArg(1), Name, *NameSpan, "data", SM)
      : checkedCString(Dispatch->getArg(1), Name, Ctx);
  if (!CString || !Ctx.hasSameType(CString->getType(), Ctx.getPointerType(Ctx.CharTy.withConst())))
    return false;
  Verified.insert(CString);
  if (Setter) {
    const auto Held = proveNamedAttributeOwner(Items[3], Value, Operation::RetainNullable, Ctx);
    const auto *ReadValue = Held ? readOwnedReference(Dispatch->getArg(2), Held->Variable, Held->Record, Claim) : nullptr;
    if (!ReadValue)
      return false;
    const Expr *Inputs[] = {Held->Construction, Held->Retain, ReadValue};
    Verified.insert(std::begin(Inputs), std::end(Inputs));
  }
  const Expr *Calls[] = {Attached, Receiver->Construction, Receiver->Retain, ReadReceiver, Dispatch};
  Operations.insert(std::begin(Calls), std::end(Calls));
  Operations.insert(Verified.begin(), Verified.end());
  return true;
}

static bool proveWriteDictionaryEntry(const FunctionDecl &Fn, const CompoundStmt &Body,
                                      llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 3 || Body.size() != 5 || !Ctx.hasSameType(Fn.getReturnType(), Ctx.IntTy))
    return false;
  const auto *Dictionary = Fn.getParamDecl(0);
  const auto *Key = Fn.getParamDecl(1);
  const auto *Value = Fn.getParamDecl(2);
  const auto Claim = Value->getType();
  const auto *Reference = Dictionary->getType()->getAs<LValueReferenceType>();
  const auto Type = Reference ? Reference->getPointeeType() : QualType();
  const auto *Record = Reference ? Type->getAsCXXRecordDecl() : nullptr;
  const auto *KeySpan = dynamicCStringSpan(*Key);
  if (!Record || !Type.isConstQualified() || Type.isVolatileQualified() || !isProvenOwner(*Record) ||
      !KeySpan || !isCPythonPointer(Claim, SM, "_object"))
    return false;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Target = localConstant(Items[1]);
  const auto *Read = Target ? readOwnedReference(Target->getInit(), Dictionary, Record, Claim) : nullptr;
  const auto Held = proveNamedAttributeOwner(Items[3], Value, Operation::Retain, Ctx);
  const auto *Set = directCall(returnedValue(Items[4]));
  llvm::SmallPtrSet<const Expr *, 8> Verified;
  if (!Attached || !Read || !Held || !Set || !fromCPython(*Set, Ctx, "dictobject.h") ||
      Set->getDirectCallee()->getName() != "PyDict_SetItemString" || Set->getNumArgs() != 3 ||
      directVariable(Set->getArg(0)) != Target ||
      !checkNamedAttributeGuard(Items[2], Target, Key, KeySpan, true, Ctx, Verified, Value))
    return false;
  const auto *Name = checkedBufferMember(Set->getArg(1), Key, *KeySpan, "data", SM);
  const auto *ReadValue = readOwnedReference(Set->getArg(2), Held->Variable, Held->Record, Claim);
  if (!Name || !ReadValue || !Ctx.hasSameType(Name->getType(), Ctx.getPointerType(Ctx.CharTy.withConst())))
    return false;
  const Expr *Proof[] = {Attached, Read, Held->Construction, Held->Retain, Name, ReadValue, Set};
  Operations.insert(std::begin(Proof), std::end(Proof));
  Operations.insert(Verified.begin(), Verified.end());
  return true;
}

static bool proveNewDictionary(const FunctionDecl &Fn, const CompoundStmt &Body,
                               llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (Fn.getNumParams() || Body.size() != 2 || !Owner || !isProvenOwner(*Owner))
    return false;
  const auto *Attached = attachmentCheck(Body.body_front(), Ctx);
  const auto *Adopt = returnedClaimConstruction(Body.body_back());
  const auto *Create = Adopt && Adopt->getNumArgs() == 1 ? directCall(Adopt->getArg(0)) : nullptr;
  if (!Attached || !Create || !fromCPython(*Create, Ctx, "dictobject.h") ||
      Create->getDirectCallee()->getName() != "PyDict_New" || Create->getNumArgs() ||
      !Ctx.hasSameType(Adopt->getType(), Fn.getReturnType()) ||
      ownerMethod(*Adopt->getConstructor(), Create->getType()) != OwnerMethod::Adopt)
    return false;
  Operations.insert(Attached);
  Operations.insert(Adopt);
  Operations.insert(Create);
  return true;
}

static bool proveNullableOwnedReference(const FunctionDecl &Fn, const CompoundStmt &Body,
                                        AdapterKind Kind,
                                    llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (Fn.getNumParams() != 1 || Body.size() != 3 || !Owner ||
      !isProvenOwner(*Owner))
    return false;

  const auto *Input = Fn.getParamDecl(0);
  if (!isCPythonPointer(Input->getType(), Ctx.getSourceManager(), "_object"))
    return false;
  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Guard = dyn_cast<IfStmt>(Items[1]);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  const auto *Empty = Guard ? returnedClaimConstruction(Guard->getThen()) : nullptr;
  if (!Attached || !Test || Test->getOpcode() != BO_EQ ||
      directVariable(Test->getLHS()) != Input || !isNullLiteral(Test->getRHS()) ||
      !Empty || !Ctx.hasSameType(Empty->getType(), Fn.getReturnType()) ||
      !isProvenEmptyOwnerInitialization(*Empty))
    return false;

  const auto *Adopt = returnedClaimConstruction(Items[2]);
  const auto *Create = Adopt && Adopt->getNumArgs() == 1 ? directCall(Adopt->getArg(0)) : nullptr;
  const bool WeakReference = Kind == AdapterKind::NewWeakReference;
  const StringRef Expected = WeakReference ? "PyWeakref_NewRef"
                             : Kind == AdapterKind::CopyDictionary ? "PyDict_Copy"
                                                                  : "PyDict_Items";
  if (!Create || !fromCPython(*Create, Ctx, WeakReference ? "weakrefobject.h" : "dictobject.h") ||
      Create->getDirectCallee()->getName() != Expected ||
      Create->getNumArgs() != (WeakReference ? 2 : 1) ||
      directVariable(Create->getArg(0)) != Input ||
      (WeakReference && !isNullLiteral(Create->getArg(1))) ||
      !Ctx.hasSameType(Create->getType(), Input->getType()) ||
      !Ctx.hasSameType(Adopt->getType(), Fn.getReturnType()) ||
      ownerMethod(*Adopt->getConstructor(), Create->getType()) != OwnerMethod::Adopt)
    return false;
  const Expr *Proof[] = {Attached, Empty, Adopt, Create};
  Operations.insert(std::begin(Proof), std::end(Proof));
  return true;
}

static bool proveNewExceptionType(const FunctionDecl &Fn, const CompoundStmt &Body,
                                  llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const auto *Owner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (Fn.getNumParams() != 3 || Body.size() != 4 || !Owner || !isProvenOwner(*Owner))
    return false;
  const auto *Name = Fn.getParamDecl(0);
  const auto *Doc = Fn.getParamDecl(1);
  const auto *Base = Fn.getParamDecl(2);
  const auto Claim = Base->getType();
  const auto *DocSpan = dynamicCStringSpan(*Doc);
  if (!DocSpan || !isCPythonPointer(Claim, SM, "_object"))
    return false;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Guard = dyn_cast<IfStmt>(Items[1]);
  const auto *And = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  if (!Attached || !And || And->getOpcode() != BO_LAnd)
    return false;
  const auto *Nonempty = dyn_cast<UnaryOperator>(And->getLHS()->IgnoreParenImpCasts());
  const auto *End = dyn_cast<BinaryOperator>(And->getRHS()->IgnoreParenImpCasts());
  const auto *Empty = Nonempty && Nonempty->getOpcode() == UO_LNot
      ? checkedBufferMember(Nonempty->getSubExpr(), Doc, *DocSpan, "empty", SM) : nullptr;
  const auto *Back = End && End->getOpcode() == BO_NE && isInteger(End->getRHS(), 0)
      ? checkedBufferMember(End->getLHS(), Doc, *DocSpan, "back", SM) : nullptr;
  const auto *Failure = dyn_cast<CompoundStmt>(Guard->getThen());
  const auto *Discard = Failure && Failure->size() == 2 ? dyn_cast<CStyleCastExpr>(Failure->body_front()) : nullptr;
  const auto *Error = Discard && Discard->getCastKind() == CK_ToVoid ? directCall(Discard->getSubExpr()) : nullptr;
  const auto *Null = Failure && Failure->size() == 2 ? returnedClaimConstruction(Failure->body_back()) : nullptr;
  if (!Empty || !Back || !Error || !fromCPython(*Error, Ctx, "pyerrors.h") ||
      Error->getDirectCallee()->getName() != "PyErr_BadArgument" || Error->getNumArgs() ||
      !Null || Null->getNumArgs() != 1 || !isNullLiteral(Null->getArg(0)) ||
      !Ctx.hasSameType(Null->getType(), Fn.getReturnType()))
    return false;

  const auto Held = proveNamedAttributeOwner(Items[2], Base, Operation::RetainNullable, Ctx);
  const auto *Adopt = returnedClaimConstruction(Items[3]);
  const auto *Create = Adopt && Adopt->getNumArgs() == 1 ? directCall(Adopt->getArg(0)) : nullptr;
  if (!Held || !Create || !fromCPython(*Create, Ctx, "pyerrors.h") ||
      Create->getDirectCallee()->getName() != "PyErr_NewExceptionWithDoc" || Create->getNumArgs() != 4 ||
      !Ctx.hasSameType(Adopt->getType(), Fn.getReturnType()) || !Ctx.hasSameType(Create->getType(), Claim) ||
      ownerMethod(*Adopt->getConstructor(), Claim) != OwnerMethod::Adopt || !isNullLiteral(Create->getArg(3)))
    return false;
  const auto *Qualified = checkedCString(Create->getArg(0), Name, Ctx);
  const auto *Optional = dyn_cast<ConditionalOperator>(Create->getArg(1)->IgnoreParenImpCasts());
  const auto *DocEmpty = Optional ? checkedBufferMember(Optional->getCond(), Doc, *DocSpan, "empty", SM) : nullptr;
  const auto *Text = Optional && isNullLiteral(Optional->getTrueExpr())
      ? checkedBufferMember(Optional->getFalseExpr(), Doc, *DocSpan, "data", SM) : nullptr;
  const auto *Parent = readOwnedReference(Create->getArg(2), Held->Variable, Held->Record, Claim);
  if (!Qualified || !DocEmpty || !Text || !Parent)
    return false;
  const Expr *Proof[] = {Attached, Empty, Back, Error, Null, Held->Construction, Held->Retain,
                         Qualified, DocEmpty, Text, Parent, Create, Adopt};
  Operations.insert(std::begin(Proof), std::end(Proof));
  return true;
}

static bool isStdErrorRecord(const CXXRecordDecl *Record, StringRef Name,
                            const SourceManager &SM) {
  return Record && Record->getIdentifier() && Record->getName() == Name &&
         Record->isInStdNamespace() && llvm::all_of(Record->redecls(), [&](const TagDecl *D) {
           return SM.isInSystemHeader(SM.getSpellingLoc(D->getLocation()));
         });
}

static const CXXMemberCallExpr *stdErrorRead(const Expr *Input, StringRef Record,
                                            StringRef Method, const ASTContext &Ctx) {
  const auto *Call = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Input));
  const auto *Callee = Call ? Call->getMethodDecl() : nullptr;
  const auto &SM = Ctx.getSourceManager();
  if (!Callee || !Callee->getIdentifier() || Callee->getName() != Method ||
      !Callee->isConst() || Callee->isVolatile() || Call->getNumArgs() ||
      !isStdErrorRecord(Callee->getParent(), Record, SM) ||
      !llvm::all_of(Callee->redecls(), [&](const FunctionDecl *D) {
        return SM.isInSystemHeader(SM.getSpellingLoc(D->getLocation()));
      }))
    return nullptr;
  return Call;
}

static const CXXMemberCallExpr *readStdErrorCode(const Expr *Input, const ParmVarDecl *Error,
                                                const ASTContext &Ctx) {
  const auto *Code = stdErrorRead(Input, "system_error", "code", Ctx);
  const auto *Ref = Code ? Code->getCallReturnType(Ctx)->getAs<LValueReferenceType>() : nullptr;
  const auto Type = Ref ? Ref->getPointeeType() : QualType();
  return Ref && Type.isConstQualified() && !Type.isVolatileQualified() &&
                 isStdErrorRecord(Type->getAsCXXRecordDecl(), "error_code", Ctx.getSourceManager()) &&
                 directVariable(Code->getImplicitObjectArgument()) == Error ? Code : nullptr;
}

static const DeclRefExpr *osErrorType(const Expr *Input, const ASTContext &Ctx) {
  const auto *Type = builtinException(Input, Ctx);
  return Type && Type->getDecl()->getName() == "PyExc_OSError" ? Type : nullptr;
}

static const CallExpr *ownedErrorArgument(const VarDecl *Owner, QualType Claim,
                                          const ASTContext &Ctx,
                                          llvm::SmallPtrSetImpl<const Expr *> &Verified) {
  const auto *Record = Owner ? Owner->getType()->getAsCXXRecordDecl() : nullptr;
  const auto *Init = Record ? dyn_cast<CXXConstructExpr>(Owner->getInit()->IgnoreImplicit()) : nullptr;
  const auto *API = Init && Init->getNumArgs() == 1 ? directCall(Init->getArg(0)) : nullptr;
  if (!API || !Ctx.hasSameType(API->getType(), Claim) || !isProvenOwner(*Record) ||
      ownerMethod(*Init->getConstructor(), Claim) != OwnerMethod::Adopt)
    return nullptr;
  Verified.insert(Init);
  return API;
}

static const CXXMemberCallExpr *checkErrorArgument(const Stmt *Item, const VarDecl *Owner,
                                                   QualType Claim, BinaryOperatorKind Op) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Guard));
  return Test && Test->getOpcode() == Op && isNullLiteral(Test->getRHS())
      ? readOwnedReference(Test->getLHS(), Owner, Owner->getType()->getAsCXXRecordDecl(), Claim)
      : nullptr;
}

static bool emptyReturn(const Stmt *Item) {
  const auto *Return = dyn_cast<ReturnStmt>(Item);
  return Return && !Return->getRetValue();
}

static bool proveWindowsError(const Stmt *Item, const VarDecl *Number, const ParmVarDecl *Error,
                              const ASTContext &Ctx,
                              llvm::SmallPtrSetImpl<const Expr *> &Verified) {
  const auto *Branch = dyn_cast<IfStmt>(Item);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Branch));
  if (!Test || Test->getOpcode() != BO_EQ)
    return false;
  const auto *Left = addressExpression(Test->getLHS());
  const auto *Right = addressExpression(Test->getRHS());
  const auto *Category = Left ? stdErrorRead(Left->getSubExpr(), "error_code", "category", Ctx) : nullptr;
  const auto *Code = Category ? readStdErrorCode(Category->getImplicitObjectArgument(), Error, Ctx) : nullptr;
  const auto *System = Right ? directCall(Right->getSubExpr()) : nullptr;
  const auto *Callee = System ? System->getDirectCallee() : nullptr;
  const auto &SM = Ctx.getSourceManager();
  if (!Code || !Callee || !Callee->getIdentifier() || Callee->getName() != "system_category" ||
      !Callee->isInStdNamespace() || System->getNumArgs() ||
      !llvm::all_of(Callee->redecls(), [&](const FunctionDecl *D) {
        return SM.isInSystemHeader(SM.getSpellingLoc(D->getLocation()));
      }) || !Ctx.hasSameType(Category->getCallReturnType(Ctx), System->getCallReturnType(Ctx)))
    return false;
  const auto *Body = dyn_cast<CompoundStmt>(Branch->getThen());
  if (!Body || Body->size() != 2 || !emptyReturn(Body->body_back()))
    return false;
  const auto *Ignore = dyn_cast<CStyleCastExpr>(Body->body_front());
  const auto *Set = Ignore && Ignore->getCastKind() == CK_ToVoid ? directCall(Ignore->getSubExpr()) : nullptr;
  if (!Set || !fromCPython(*Set, Ctx, "pyerrors.h") ||
      Set->getDirectCallee()->getName() != "PyErr_SetExcFromWindowsErr" || Set->getNumArgs() != 2 ||
      !isCPythonPointer(Set->getType(), SM, "_object") || directVariable(Set->getArg(1)) != Number)
    return false;
  const auto *Exception = osErrorType(Set->getArg(0), Ctx);
  if (!Exception)
    return false;
  const Expr *Proof[] = {Code, Category, System, Left, Right, Test, Set, Exception};
  Verified.insert(std::begin(Proof), std::end(Proof));
  return true;
}

static bool proveNativeErrorMessage(const FunctionDecl &Fn, const CompoundStmt &Body,
                                    llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  if (!Fn.getReturnType()->isVoidType() || Fn.getNumParams() != 1 || Body.size() != 2)
    return false;

  const auto *Error = Fn.getParamDecl(0);
  const auto *Ref = Error->getType()->getAs<LValueReferenceType>();
  const auto Type = Ref ? Ref->getPointeeType() : QualType();
  if (!Ref || !Type.isConstQualified() || Type.isVolatileQualified() ||
      !isStdErrorRecord(Type->getAsCXXRecordDecl(), "exception", Ctx.getSourceManager()))
    return false;

  const auto *Attached = attachmentCheck(Body.body_front(), Ctx);
  const auto *Set = directCall(dyn_cast<Expr>(Body.body_back()));
  if (!Attached || !Set || Set->getNumArgs() != 2 ||
      !fromCPython(*Set, Ctx, "pyerrors.h") ||
      Set->getDirectCallee()->getName() != "PyErr_SetString")
    return false;

  const auto *Exception = builtinException(Set->getArg(0), Ctx);
  const auto *Message = stdErrorRead(Set->getArg(1), "exception", "what", Ctx);
  if (!Exception || !Message || directVariable(Message->getImplicitObjectArgument()) != Error ||
      !Ctx.hasSameType(Message->getType(), Ctx.getPointerType(Ctx.CharTy.withConst())))
    return false;
  const auto Name = Exception->getDecl()->getName();
  if (Name != "PyExc_RuntimeError" && Name != "PyExc_OverflowError" &&
      Name != "PyExc_IndexError" && Name != "PyExc_ValueError")
    return false;

  const Expr *Proof[] = {Attached, Set, Exception, Message};
  Operations.insert(std::begin(Proof), std::end(Proof));
  return true;
}

static bool proveSystemError(const FunctionDecl &Fn, const CompoundStmt &Body,
                             llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const bool Windows = Ctx.getTargetInfo().getTriple().isOSWindows();
  if (!Fn.getReturnType()->isVoidType() || Fn.getNumParams() != 1 ||
      Body.size() != (Windows ? 9 : 8))
    return false;
  const auto *Error = Fn.getParamDecl(0);
  const auto *Ref = Error->getType()->getAs<LValueReferenceType>();
  if (!Ref || !Ref->getPointeeType().isConstQualified() || Ref->getPointeeType().isVolatileQualified() ||
      !isStdErrorRecord(Ref->getPointeeType()->getAsCXXRecordDecl(), "system_error", SM))
    return false;

  auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(*Items++, Ctx);
  const auto *Number = localConstant(*Items++);
  const auto *Value = Number ? stdErrorRead(Number->getInit(), "error_code", "value", Ctx) : nullptr;
  const auto *Code = Value ? readStdErrorCode(Value->getImplicitObjectArgument(), Error, Ctx) : nullptr;
  if (!Attached || !Code || !Ctx.hasSameType(Number->getType(), Ctx.IntTy.withConst()) ||
      !Ctx.hasSameType(Value->getType(), Ctx.IntTy))
    return false;
  llvm::SmallPtrSet<const Expr *, 32> Verified;
  if (Windows && !proveWindowsError(*Items++, Number, Error, Ctx, Verified))
    return false;

  const auto *NumberOwner = localConstant(Items[0]);
  const auto *NumberInit = NumberOwner ? dyn_cast<CXXConstructExpr>(NumberOwner->getInit()->IgnoreImplicit()) : nullptr;
  const auto *Scalar = NumberInit && NumberInit->getNumArgs() == 1 ? directCall(NumberInit->getArg(0)) : nullptr;
  if (operation(Scalar, Ctx) != Operation::Scalar || Scalar->getDirectCallee()->getName() != "PyLong_FromLong" ||
      directVariable(Scalar->getArg(0)) != Number)
    return false;
  const auto Claim = Scalar->getType();
  const auto *NumberRead = checkErrorArgument(Items[1], NumberOwner, Claim, BO_EQ);
  if (!ownedErrorArgument(NumberOwner, Claim, Ctx, Verified) || !NumberRead ||
      !emptyReturn(cast<IfStmt>(Items[1])->getThen()))
    return false;

  const auto *MessageOwner = localConstant(Items[2]);
  const auto *Decode = ownedErrorArgument(MessageOwner, Claim, Ctx, Verified);
  if (!Decode || !fromCPython(*Decode, Ctx, "unicodeobject.h") ||
      Decode->getDirectCallee()->getName() != "PyUnicode_DecodeFSDefault" || Decode->getNumArgs() != 1)
    return false;
  const auto *Message = stdErrorRead(Decode->getArg(0), "runtime_error", "what", Ctx);
  if (!Message)
    Message = stdErrorRead(Decode->getArg(0), "exception", "what", Ctx);
  if (!Message)
    Message = stdErrorRead(Decode->getArg(0), "system_error", "what", Ctx);
  const auto *MessageRead = checkErrorArgument(Items[3], MessageOwner, Claim, BO_EQ);
  if (!Message || directVariable(Message->getImplicitObjectArgument()) != Error ||
      !Ctx.hasSameType(Message->getType(), Ctx.getPointerType(Ctx.CharTy.withConst())) ||
      !MessageRead || !emptyReturn(cast<IfStmt>(Items[3])->getThen()))
    return false;

  const auto *Instance = localConstant(Items[4]);
  const auto *Create = ownedErrorArgument(Instance, Claim, Ctx, Verified);
  const auto *Ctor = Create ? Create->getDirectCallee() : nullptr;
  if (!Ctor || !Ctor->getIdentifier() || Ctor->getName() != "PyObject_CallFunctionObjArgs" ||
      !Ctor->isVariadic() || !Ctor->isExternC() || Ctor->isInvalidDecl() || Ctor->getNumParams() != 1 ||
      !Ctx.hasSameType(Ctor->getParamDecl(0)->getType(), Claim) || Create->getNumArgs() != 4 ||
      !llvm::all_of(Ctor->redecls(), [&](const FunctionDecl *Decl) {
        return inCPythonHeaders(SM, Decl->getLocation(), "abstract.h");
      }))
    return false;
  const auto *Builtin = osErrorType(Create->getArg(0), Ctx);
  const auto *First = readOwnedReference(Create->getArg(1), NumberOwner,
                                         NumberOwner->getType()->getAsCXXRecordDecl(), Claim);
  const auto *Second = readOwnedReference(Create->getArg(2), MessageOwner,
                                          MessageOwner->getType()->getAsCXXRecordDecl(), Claim);
  const auto *End = dyn_cast<CXXStaticCastExpr>(Create->getArg(3)->IgnoreParenImpCasts());
  const auto *InstanceRead = checkErrorArgument(Items[5], Instance, Claim, BO_NE);
  const auto *Set = InstanceRead ? directCall(cast<IfStmt>(Items[5])->getThen()) : nullptr;
  if (!Builtin || !First || !Second || !End ||
      (End->getCastKind() != CK_NoOp && End->getCastKind() != CK_NullToPointer) ||
      !isNullLiteral(End->getSubExprAsWritten()) || !Ctx.hasSameType(End->getType(), Claim) ||
      !Set || !fromCPython(*Set, Ctx, "pyerrors.h") || Set->getNumArgs() != 2 ||
      Set->getDirectCallee()->getName() != "PyErr_SetObject" || !Set->getType()->isVoidType())
    return false;
  const auto *Exception = osErrorType(Set->getArg(0), Ctx);
  const auto *ErrorValue = readOwnedReference(Set->getArg(1), Instance,
                                              Instance->getType()->getAsCXXRecordDecl(), Claim);
  if (!Exception || !ErrorValue)
    return false;
  const Expr *Proof[] = {Attached, Value, Code, Scalar, NumberRead, Decode, Message, MessageRead,
                         Create, Builtin, First, Second, End, InstanceRead, Set, Exception, ErrorValue};
  Operations.insert(Verified.begin(), Verified.end());
  Operations.insert(std::begin(Proof), std::end(Proof));
  return true;
}

static bool proveTypeMROReference(
    const FunctionDecl &Fn, const CompoundStmt &Body,
    llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const auto *ReturnOwner = Fn.getReturnType()->getAsCXXRecordDecl();
  if (!ReturnOwner || !isProvenOwner(*ReturnOwner) || Body.size() != 4 ||
      Fn.getNumParams() != 1)
    return false;
  const auto *Type = Fn.getParamDecl(0);
  if (!isCPythonPointer(Type->getType(), SM, "_typeobject"))
    return false;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Missing = dyn_cast<IfStmt>(Items[1]);
  const auto *Test = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Missing));
  const auto *Failure = Missing ? dyn_cast<CompoundStmt>(Missing->getThen()) : nullptr;
  if (!Attached || !Test || Test->getOpcode() != BO_EQ ||
      directVariable(Test->getLHS()) != Type || !isNullLiteral(Test->getRHS()) ||
      !Failure || Failure->size() != 2)
    return false;
  const auto *Discard = dyn_cast<CStyleCastExpr>(Failure->body_front());
  const auto *Error = Discard && Discard->getCastKind() == CK_ToVoid
      ? directCall(Discard->getSubExpr()) : nullptr;
  const auto *Empty = returnedClaimConstruction(Failure->body_back());
  if (!Error || !fromCPython(*Error, Ctx, "pyerrors.h") ||
      Error->getDirectCallee()->getName() != "PyErr_BadArgument" || Error->getNumArgs() ||
      !Empty || Empty->getNumArgs() != 1 || !isNullLiteral(Empty->getArg(0)) ||
      !Ctx.hasSameType(Empty->getType(), Fn.getReturnType()))
    return false;

  const auto *Receiver = localConstant(Items[2]);
  const auto *Init = Receiver ? dyn_cast<CXXConstructExpr>(Receiver->getInit()->IgnoreImplicit()) : nullptr;
  const auto *Keep = Init && Init->getNumArgs() == 1 ? directCall(Init->getArg(0)) : nullptr;
  if (!Keep || operation(Keep, Ctx) != Operation::Retain || Keep->getNumArgs() != 1 ||
      !Ctx.hasSameUnqualifiedType(Init->getType(), Fn.getReturnType()) ||
      ownerMethod(*Init->getConstructor(), Keep->getType()) != OwnerMethod::Adopt)
    return false;
  const auto *Upcast = dyn_cast<CXXReinterpretCastExpr>(Keep->getArg(0)->IgnoreParenImpCasts());
  if (!Upcast || Upcast->getCastKind() != CK_BitCast ||
      directVariable(Upcast->getSubExpr()) != Type ||
      !isCPythonPointer(Upcast->getType(), SM, "_object"))
    return false;

  const auto *Result = returnedClaimConstruction(Items[3]);
  const auto *Get = Result && Result->getNumArgs() == 1 ? directCall(Result->getArg(0)) : nullptr;
  if (!Get || !fromCPython(*Get, Ctx, "object.h") ||
      Get->getDirectCallee()->getName() != "PyObject_GetAttrString" || Get->getNumArgs() != 2 ||
      !Ctx.hasSameType(Result->getType(), Fn.getReturnType()) ||
      !Ctx.hasSameType(Get->getType(), Upcast->getType()) ||
      ownerMethod(*Result->getConstructor(), Get->getType()) != OwnerMethod::Adopt ||
      !isLiteralText(Get->getArg(1), "__mro__"))
    return false;
  const auto *ReceiverRead = readOwnedReference(Get->getArg(0), Receiver,
                                                ReturnOwner, Get->getType());
  if (!ReceiverRead)
    return false;

  const Expr *Proof[] = {Attached, Error, Empty, Init, Keep, Upcast, Result, Get, ReceiverRead};
  Operations.insert(std::begin(Proof), std::end(Proof));
  return true;
}

static const CXXMemberCallExpr *releaseListReference(const Expr *Expression, const VarDecl *Variable,
                                                     const CXXRecordDecl *Owner, QualType Claim) {
  const auto *Call = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Expression));
  const auto *Method = Call ? Call->getMethodDecl() : nullptr;
  return Method && Method->getParent()->getCanonicalDecl() == Owner->getCanonicalDecl() &&
                 ownerMethod(*Method, Claim) == OwnerMethod::Release && !Call->getNumArgs() &&
                 directVariable(Call->getImplicitObjectArgument()) == Variable ? Call : nullptr;
}

static bool proveListWriter(const FunctionDecl &Fn, const CompoundStmt &Body,
                            llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const auto Claim = Fn.getReturnType();
  if (Fn.getNumParams() != 2 || Body.size() != 6 || !isCPythonPointer(Claim, SM, "_object"))
    return false;
  const auto *Count = Fn.getParamDecl(0);
  const auto *Writer = Fn.getParamDecl(1);
  if (!Ctx.hasSameType(Count->getType(), Ctx.getSizeType()) ||
      !Writer->getType()->isRValueReferenceType() || !Writer->hasAttr<NoEscapeAttr>())
    return false;

  const auto Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Limit = dyn_cast<IfStmt>(Items[1]);
  const auto *Compare = dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(Limit));
  const auto *Failure = Compare ? directCall(returnedValue(Limit->getThen())) : nullptr;
  const auto *Error = Failure ? Failure->getDirectCallee() : nullptr;
  if (!Attached || !Compare || Compare->getOpcode() != BO_GT ||
      directVariable(Compare->getLHS()) != Count || !Error || Failure->getNumArgs() ||
      adapterKind(*Error) != AdapterKind::ErrorIndicator || !hasProvenCPythonAdapter(*Error))
    return false;

  const auto *List = localVariable(Items[2]);
  const auto *Owner = List ? List->getType()->getAsCXXRecordDecl() : nullptr;
  const auto *Init = Owner && isProvenOwner(*Owner) ? exportClaimConstruction(List, Owner, Claim) : nullptr;
  const auto *Allocate = Init ? directCall(Init->getArg(0)) : nullptr;
  if (!Allocate || !fromCPython(*Allocate, Ctx, "listobject.h") ||
      Allocate->getDirectCallee()->getName() != "PyList_New" || Allocate->getNumArgs() != 1 ||
      !Ctx.hasSameType(Allocate->getType(), Claim))
    return false;
  const auto *Length = dyn_cast<CXXStaticCastExpr>(Allocate->getArg(0)->IgnoreParenImpCasts());
  const auto Maximum = Compare->getRHS()->getIntegerConstantExpr(Ctx);
  if (!Length || !Length->getType()->isSignedIntegerType() || directVariable(Length->getSubExpr()) != Count ||
      !Maximum || Maximum->isNegative() || Maximum->getActiveBits() >= Ctx.getIntWidth(Length->getType()))
    return false;
  const auto *ListGuard = nullReturnGuard(Items[3], BO_EQ);
  const auto *CheckList = ListGuard && isNullLiteral(ListGuard->getRHS())
                             ? readOwnedReference(ListGuard->getLHS(), List, Owner, Claim) : nullptr;

  const auto *Loop = dyn_cast<ForStmt>(Items[4]);
  const auto *LoopBody = Loop ? dyn_cast<CompoundStmt>(Loop->getBody()) : nullptr;
  if (!CheckList || !LoopBody || LoopBody->size() != 3 || !Loop->getInit() || !Loop->getInc() ||
      Loop->getConditionVariable())
    return false;
  const auto *Index = localVariable(Loop->getInit());
  const auto *Test = dyn_cast_or_null<BinaryOperator>(Loop->getCond());
  const auto *Advance = dyn_cast<UnaryOperator>(Loop->getInc());
  if (!Index || !Ctx.hasSameType(Index->getType(), Count->getType()) || !Index->getInit() ||
      !isInteger(Index->getInit(), 0) || !Test || Test->getOpcode() != BO_LT ||
      directVariable(Test->getLHS()) != Index || directVariable(Test->getRHS()) != Count ||
      !Advance || Advance->getOpcode() != UO_PreInc || directVariable(Advance->getSubExpr()) != Index)
    return false;

  const auto Entries = LoopBody->body_begin();
  const auto *Item = localVariable(Entries[0]);
  const auto *Write = Item && Item->getInit() ? dyn_cast<CXXOperatorCallExpr>(Item->getInit()->IgnoreImplicit()) : nullptr;
  if (!Write || Write->getOperator() != OO_Call || Write->getNumArgs() != 2 ||
      directVariable(Write->getArg(0)) != Writer || directVariable(Write->getArg(1)) != Index ||
      !Ctx.hasSameType(Item->getType(), List->getType()) || !Ctx.hasSameType(Write->getType(), List->getType()))
    return false;
  const auto *ItemGuard = nullReturnGuard(Entries[1], BO_EQ);
  const auto *CheckItem = ItemGuard && isNullLiteral(ItemGuard->getRHS())
                             ? readOwnedReference(ItemGuard->getLHS(), Item, Owner, Claim) : nullptr;
  const auto *Status = nullReturnGuard(Entries[2], BO_LT);
  const auto *Set = Status ? directCall(Status->getLHS()) : nullptr;
  if (!CheckItem || !Set || !isInteger(Status->getRHS(), 0) || !fromCPython(*Set, Ctx, "listobject.h") ||
      Set->getDirectCallee()->getName() != "PyList_SetItem" || Set->getNumArgs() != 3)
    return false;
  const auto *ReadList = readOwnedReference(Set->getArg(0), List, Owner, Claim);
  const auto *Position = dyn_cast<CXXStaticCastExpr>(Set->getArg(1)->IgnoreParenImpCasts());
  const auto *Transfer = releaseListReference(Set->getArg(2), Item, Owner, Claim);
  const auto *Result = releaseListReference(returnedValue(Items[5]), List, Owner, Claim);
  if (!ReadList || !Position || !Ctx.hasSameType(Position->getType(), Length->getType()) ||
      directVariable(Position->getSubExpr()) != Index || !Transfer || !Result)
    return false;

  // The writer receives only the index and cannot obtain the list. Every slot
  // acquires an item before the list claim can leave the function. The callback
  // itself is still subject to the ordinary call and lifetime checks.
  const Expr *Verified[] = {Attached, Failure, Init, Allocate, CheckList, CheckItem,
                            ReadList, Transfer, Set, Result};
  Operations.insert(std::begin(Verified), std::end(Verified));
  return true;
}

static const Expr *storeNumberOutput(const Stmt *Item, const ParmVarDecl *Output) {
  const auto *Assignment = dyn_cast<BinaryOperator>(Item);
  return Assignment && Assignment->getOpcode() == BO_Assign &&
                 directVariable(Assignment->getLHS()) == Output
             ? Assignment->getRHS() : nullptr;
}

static bool proveReadNumber(const FunctionDecl &Fn, const CompoundStmt &Body,
                             llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const bool Float = Body.size() == 8;
  if (Fn.getNumParams() != 2 || (!Float && Body.size() != 7) ||
      !Ctx.hasSameType(Fn.getReturnType(), Ctx.BoolTy) || !returnsTrue(Body.body_back()))
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto *Output = Fn.getParamDecl(1);
  const auto *Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  if (!Attached || !isCPythonPointer(Input->getType(), Ctx.getSourceManager(), "_object") ||
      !returnsFalseOnNull(Items[1], Input))
    return false;

  llvm::SmallPtrSet<const Expr *, 8> Verified;
  if (Float && !proveBuiltinTypeCheck(negatedOperand(returnsFalseOn(Items[2])), Input,
                                      "PyFloat_Type", "floatobject.h", Ctx, Verified, false))
    return false;
  const auto *Number = Items + (Float ? 3 : 2);
  const auto *Owner = retainLocalOwner(Number[0], Input, Ctx, Verified);
  const auto *Converted = localConstant(Number[1]);
  const auto *Read = Converted ? directCall(Converted->getInit()) : nullptr;
  if (!Owner || !Read || !fromCPython(*Read, Ctx, Float ? "floatobject.h" : "longobject.h") ||
      Read->getNumArgs() != 1)
    return false;

  const auto API = Read->getDirectCallee()->getName();
  QualType ValueType = Float ? (API == "PyFloat_AsDouble" ? Ctx.DoubleTy : QualType())
                             : llvm::StringSwitch<QualType>(API)
                                   .Case("PyLong_AsLong", Ctx.LongTy)
                                   .Case("PyLong_AsUnsignedLong", Ctx.UnsignedLongTy)
                                   .Case("PyLong_AsLongLong", Ctx.LongLongTy)
                                   .Case("PyLong_AsUnsignedLongLong", Ctx.UnsignedLongLongTy)
                                   .Case("PyLong_AsDouble", Ctx.DoubleTy)
                                   .Default(QualType());
  const auto *Object = readOwnedReference(Read->getArg(0), Owner,
                                           Owner->getType()->getAsCXXRecordDecl(), Input->getType());
  if (ValueType.isNull() || !Object || !Ctx.hasSameType(Read->getType(), ValueType) ||
      !Ctx.hasSameType(Output->getType(), Ctx.getLValueReferenceType(ValueType)))
    return false;

  const auto *Condition = fastcallComparison(returnsFalseOn(Number[2]), BO_LAnd);
  const auto *Sentinel = Condition ? fastcallComparison(Condition->getLHS(), BO_EQ) : nullptr;
  const auto *Cast = Sentinel ? dyn_cast<CXXStaticCastExpr>(Sentinel->getRHS()->IgnoreParenImpCasts()) : nullptr;
  const auto *Pending = Condition ? directCall(Condition->getRHS()) : nullptr;
  const auto *Error = Pending ? Pending->getDirectCallee() : nullptr;
  const auto *Stored = storeNumberOutput(Number[3], Output);
  if (!Cast || !Ctx.hasSameType(Cast->getType(), ValueType) ||
      !usesNumberErrorSentinel(Cast->getSubExpr(), true) ||
      directVariable(Sentinel->getLHS()) != Converted || !Error || Pending->getNumArgs() ||
      adapterKind(*Error) != AdapterKind::ErrorIndicator || !hasProvenCPythonAdapter(*Error) ||
      !Stored || directVariable(Stored) != Converted)
    return false;

  Operations.insert(Verified.begin(), Verified.end());
  Operations.insert(Attached);
  Operations.insert(Object);
  Operations.insert(Read);
  return true;
}

static bool compactIntegerSDKCall(const CallExpr *Call, const ASTContext &Ctx,
                                  StringRef API, StringRef SDKInline) {
  if (!Call || Call->getNumArgs() != 1)
    return false;
  const auto *Target = Call->getDirectCallee();
  if (!Target || !Target->getIdentifier())
    return false;
  if (Target->getName() == API)
    return fromCPython(*Call, Ctx, "longobject.h");
  return Target->getName() == SDKInline && Target->isInlined() &&
         fromCPython(*Call, Ctx, "longintrepr.h");
}

static bool proveCompactInteger(const FunctionDecl &Fn, const CompoundStmt &Body,
                                 llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  if (Fn.getNumParams() != 2 || Body.size() != 7 ||
      !Ctx.hasSameType(Fn.getReturnType(), Ctx.BoolTy) || !returnsTrue(Body.body_back()))
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto *Output = Fn.getParamDecl(1);
  const auto *Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  llvm::SmallPtrSet<const Expr *, 4> Verified;
  if (!Attached || !isCPythonPointer(Input->getType(), SM, "_object") ||
      !returnsFalseOnNull(Items[1], Input) ||
      !proveExactBuiltinType(negatedOperand(returnsFalseOn(Items[2])), Input,
                             "PyLong_Type", "object.h", Ctx, Verified))
    return false;

  const auto *Integer = localConstant(Items[3]);
  const auto *Cast = Integer ? dyn_cast<CXXReinterpretCastExpr>(Integer->getInit()->IgnoreImplicit()) : nullptr;
  const auto Pointee = Cast ? Cast->getType()->getPointeeType() : QualType();
  if (!Cast || Cast->getCastKind() != CK_BitCast || directVariable(Cast->getSubExpr()) != Input ||
      Pointee.isNull() || !Pointee.isConstQualified() || Pointee.isVolatileQualified() ||
      !isCPythonPointer(Ctx.getPointerType(Pointee.getUnqualifiedType()), SM, "_longobject"))
    return false;

  const auto *Check = directCall(negatedOperand(returnsFalseOn(Items[4])));
  const auto *Read = directCall(storeNumberOutput(Items[5], Output));
  if (!compactIntegerSDKCall(Check, Ctx, "PyUnstable_Long_IsCompact", "_PyLong_IsCompact") ||
      !Ctx.hasSameType(Check->getType(), Ctx.IntTy) ||
      directVariable(Check->getArg(0)) != Integer ||
      !compactIntegerSDKCall(Read, Ctx, "PyUnstable_Long_CompactValue", "_PyLong_CompactValue") ||
      directVariable(Read->getArg(0)) != Integer || !Read->getType()->isSignedIntegerType() ||
      !Ctx.hasSameType(Output->getType(), Ctx.getLValueReferenceType(Read->getType())))
    return false;

  Operations.insert(Verified.begin(), Verified.end());
  Operations.insert(Attached);
  Operations.insert(Cast);
  Operations.insert(Check);
  Operations.insert(Read);
  return true;
}

static bool proveAcceptsBuiltin(const FunctionDecl &Fn, const CompoundStmt &Body,
                                 llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const ASTContext &Ctx = Fn.getASTContext();
  if (Fn.getNumParams() != 1 || Body.size() != 3 ||
      !Ctx.hasSameType(Fn.getReturnType(), Ctx.BoolTy))
    return false;
  const auto *Input = Fn.getParamDecl(0);
  const auto *Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Check = directCall(returnedValue(Items[2]));
  if (!Attached || !isCPythonPointer(Input->getType(), Ctx.getSourceManager(), "_object") ||
      !returnsFalseOnNull(Items[1], Input) || !Check ||
      !fromCPython(*Check, Ctx, "object.h") || Check->getNumArgs() != 2)
    return false;

  const auto *Address = addressExpression(Check->getArg(1));
  const auto *Type = Address ? directVariable(Address->getSubExpr()) : nullptr;
  if (!Type || !Type->getIdentifier())
    return false;
  const auto Name = Type->getName();
  const bool Exact = Check->getDirectCallee()->getName() == "Py_IS_TYPE";
  StringRef Header;
  if (Exact)
    Header = llvm::StringSwitch<StringRef>(Name)
                 .Case("PyTuple_Type", "tupleobject.h")
                 .Case("PyMemoryView_Type", "memoryobject.h")
                 .Default("");
  else
    Header = llvm::StringSwitch<StringRef>(Name)
                 .Case("PyDict_Type", "dictobject.h")
                 .Case("PyList_Type", "listobject.h")
                 .Case("PyTuple_Type", "tupleobject.h")
                 .Case("PyBytes_Type", "bytesobject.h")
                 .Default("");
  if (Header.empty() || !proveBuiltinTypeCheck(Check, Input, Name, Header, Ctx, Operations, Exact))
    return false;
  Operations.insert(Attached);
  return true;
}

static bool proveRetainResult(const FunctionDecl &Fn, const CompoundStmt &Body,
                              llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto &Ctx = Fn.getASTContext();
  const auto Claim = Fn.getReturnType();
  if (Fn.getNumParams() != 1 || Body.size() != 3 ||
      !isCPythonPointer(Claim, Ctx.getSourceManager(), "_object"))
    return false;
  const auto *Object = Fn.getParamDecl(0);
  const auto *Items = Body.body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *Missing = nullReturnGuard(Items[1], BO_EQ);
  const auto *Retain = directCall(returnedValue(Items[2]));
  if (!Attached || !Ctx.hasSameType(Object->getType(), Claim) || !Missing ||
      directVariable(Missing->getLHS()) != Object || !isNullLiteral(Missing->getRHS()) ||
      !Retain || operation(Retain, Ctx) != Operation::Retain ||
      directVariable(Retain->getArg(0)) != Object)
    return false;
  Operations.insert(Attached);
  Operations.insert(Retain);
  return true;
}

static bool proveAdapter(const FunctionDecl &Function,
                         llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  AdapterKind Kind = adapterKind(Function);
  if (Kind == AdapterKind::ReferenceRelease)
    return proveReferenceRelease(Function, Operations);
  if (Kind == AdapterKind::ReferenceAdopt)
    return proveReferenceAdopt(Function, Operations);
  // Stateful adapter templates must prove their body after instantiation.
  const bool ConcreteAdapter =
      (Kind == AdapterKind::BytesView || Kind == AdapterKind::WriteList) &&
      !Function.isDependentContext() &&
      Function.getTemplatedKind() == FunctionDecl::TK_FunctionTemplateSpecialization;
  if (Kind == AdapterKind::None || !Body || Function.isCXXInstanceMember() ||
      Function.isVariadic() || Function.isExternC() ||
      (Kind != AdapterKind::DeallocEntry && !ConcreteAdapter &&
       Function.getTemplatedKind() != FunctionDecl::TK_NonTemplate))
    return false;
  if (Kind == AdapterKind::ModuleState)
    return proveModuleStateAdapter(Function, *Body, Operations).has_value();
  if (Kind == AdapterKind::DeallocEntry)
    return freeEntryCall(Function, *Body, Operations) != nullptr;
  if (Kind == AdapterKind::Allocate)
    return proveAllocationAdapter(Function, *Body, Operations);
  if (Kind == AdapterKind::Finalize)
    return proveFinalizationAdapter(Function, *Body, Operations);
  if (Kind == AdapterKind::ErrorIndicator)
    return proveErrorIndicator(Function, *Body, Operations);
  if (Kind == AdapterKind::ModuleMember || Kind == AdapterKind::PublishNamedMember)
    return proveModuleMember(Function, *Body, Kind == AdapterKind::PublishNamedMember, Operations);
  if (Kind == AdapterKind::RetainRegistrationObject || Kind == AdapterKind::RetainModuleName)
    return proveRegistrationReference(Function, *Body, Kind, Operations);
  if (Kind == AdapterKind::PublishExportNames)
    return provePublishExportNames(Function, *Body, Operations);
  if (Kind == AdapterKind::DictionaryReference)
    return proveDictionaryReference(Function, *Body, Operations) ||
           proveLegacyDictionaryReference(Function, *Body, Operations) ||
           proveDictionaryDefaultMethod(Function, *Body, Operations);
  if (Kind == AdapterKind::SetTypeAttribute)
    return proveTypeAttributeSetter(Function, *Body, Operations);
  if (Kind == AdapterKind::GetAttribute)
    return proveGetAttribute(Function, *Body, Operations);
  if (Kind == AdapterKind::ReadNamedAttribute || Kind == AdapterKind::WriteNamedAttribute)
    return proveNamedAttribute(Function, *Body, Kind == AdapterKind::WriteNamedAttribute, Operations);
  if (Kind == AdapterKind::NewDictionary)
    return proveNewDictionary(Function, *Body, Operations);
  if (Kind == AdapterKind::CopyDictionary || Kind == AdapterKind::DictionaryItems ||
      Kind == AdapterKind::NewWeakReference)
    return proveNullableOwnedReference(Function, *Body, Kind, Operations);
  if (Kind == AdapterKind::WriteDictionaryEntry)
    return proveWriteDictionaryEntry(Function, *Body, Operations);
  if (Kind == AdapterKind::NewExceptionType)
    return proveNewExceptionType(Function, *Body, Operations);
  if (Kind == AdapterKind::RaiseError)
    return proveRaiseError(Function, *Body, Operations);
  if (Kind == AdapterKind::IsNone || Kind == AdapterKind::IsExactInt || Kind == AdapterKind::IsExactTuple ||
      Kind == AdapterKind::AsDouble || Kind == AdapterKind::AsInt64 ||
      Kind == AdapterKind::SequenceSize || Kind == AdapterKind::SequenceItem)
    return proveScalarAdapter(Function, *Body, Kind, Operations);
  if (Kind == AdapterKind::ExactBoolean)
    return proveExactBoolean(Function, *Body, Operations);
  if (Kind == AdapterKind::WriteBoolean)
    return proveWriteBoolean(Function, *Body, Operations);
  if (Kind == AdapterKind::WriteNumber)
    return proveWriteNumber(Function, *Body, Operations);
  if (Kind == AdapterKind::ReadNumber)
    return proveReadNumber(Function, *Body, Operations);
  if (Kind == AdapterKind::CompactInteger)
    return proveCompactInteger(Function, *Body, Operations);
  if (Kind == AdapterKind::AcceptsBuiltin)
    return proveAcceptsBuiltin(Function, *Body, Operations);
  if (Kind == AdapterKind::RetainResult)
    return proveRetainResult(Function, *Body, Operations);
  if (Kind == AdapterKind::NoneReference)
    return proveNoneReference(Function, *Body, Operations);
  if (Kind == AdapterKind::WriteAddressCapsule)
    return proveWriteAddressCapsule(Function, *Body, Operations);
  if (Kind == AdapterKind::ReadAddressCapsule)
    return proveReadAddressCapsule(Function, *Body, Operations);
  if (Kind == AdapterKind::UnicodeType || Kind == AdapterKind::IntegerType)
    return proveBuiltinSubtype(Function, *Body, Operations, Kind == AdapterKind::IntegerType);
  if (Kind == AdapterKind::IndexReference)
    return proveIndexReference(Function, *Body, Operations);
  if (Kind == AdapterKind::UTF8View)
    return proveUTF8View(Function, *Body, Operations) != nullptr;
  if (Kind == AdapterKind::UTF8CString)
    return proveUTF8CString(Function, *Body, Operations) != nullptr;
  if (Kind == AdapterKind::ReadCharacter)
    return proveReadCharacter(Function, *Body, Operations);
  if (Kind == AdapterKind::WriteUTF16)
    return proveWriteUTF16(Function, *Body, Operations);
  if (Kind == AdapterKind::EncodeUnicode)
    return proveUnicodeEncoder(Function, *Body, Operations);
  if (Kind == AdapterKind::SequenceSnapshot)
    return proveSequenceSnapshot(Function, *Body, Operations);
  if (Kind == AdapterKind::WriteList)
    return proveListWriter(Function, *Body, Operations);
  if (Kind == AdapterKind::MakeBytes || Kind == AdapterKind::MakeFloatByteArray ||
      Kind == AdapterKind::WriteUTF8 || Kind == AdapterKind::WriteFilesystemUTF8 || Kind == AdapterKind::WriteBytes)
    return proveCopyFromView(Function, *Body, Kind, Operations);
  if (Kind == AdapterKind::BytesView)
    return proveBytesView(Function, *Body, Operations);
  if (Kind == AdapterKind::BytesReference)
    return proveBytesReference(Function, *Body, Operations);
  if (Kind == AdapterKind::DescriptorSlot)
    return proveDescriptorSlot(Function, *Body, Operations);
  if (Kind == AdapterKind::ConstructorError)
    return proveConstructorError(Function, *Body, Operations);
  if (Kind == AdapterKind::SystemError)
    return proveSystemError(Function, *Body, Operations);
  if (Kind == AdapterKind::NativeErrorMessage)
    return proveNativeErrorMessage(Function, *Body, Operations);
  if (Kind == AdapterKind::TypeMROReference)
    return proveTypeMROReference(Function, *Body, Operations);
  if (Kind == AdapterKind::NativeRecordAddress)
    return proveNativeRecordAddress(Function, *Body, Operations);
  if (Kind == AdapterKind::WeakReferenceTarget)
    return proveWeakReferenceTarget(Function, *Body, Operations);
  if (Kind == AdapterKind::OwnedTupleSize || Kind == AdapterKind::OwnedTupleItem)
    return proveOwnedTupleAccess(Function, *Body, Kind, Operations);
  if (Kind == AdapterKind::IsTypeReference)
    return proveIsTypeReference(Function, *Body, Operations);
  if (Kind == AdapterKind::TypeModuleReference)
    return proveTypeModuleReference(Function, *Body, Operations);
  if (Kind == AdapterKind::ReplaceOwnedReference)
    return proveReplaceOwnedReference(Function, *Body, Operations);
  if (Kind == AdapterKind::RegisteredBaseModule)
    return proveRegisteredBaseModule(Function, *Body, Operations);
  if (Kind == AdapterKind::ObjectModuleReference)
    return proveObjectModuleReference(Function, *Body, Operations);
  if (Kind == AdapterKind::ReferenceBorrow)
    return proveReferenceBorrow(Function, *Body, Operations);
  if (Body->size() != 1)
    return false;
  const Expr *Result = returnedValue(*Body->body_begin());
  if (!Result)
    return false;
  return Kind == AdapterKind::TypeSlot ? proveSlotBody(Function, Result, Operations)
                                       : proveVectorBody(Function, Kind, Result, Operations);
}

bool hasProvenCPythonAdapter(const FunctionDecl &Function) {
  llvm::SmallPtrSet<const Expr *, 4> Operations;
  return proveAdapter(Function, Operations);
}

bool requiresCheckedCPythonAdapterCall(const FunctionDecl &Function) {
  switch (adapterKind(Function)) {
  case AdapterKind::None:
    return false;
  case AdapterKind::ModuleState:
  case AdapterKind::ErrorIndicator:
  case AdapterKind::ModuleMember:
  case AdapterKind::PublishNamedMember:
  case AdapterKind::RetainRegistrationObject:
  case AdapterKind::RetainModuleName:
  case AdapterKind::PublishExportNames:
  case AdapterKind::DictionaryReference:
  case AdapterKind::SetTypeAttribute:
  case AdapterKind::GetAttribute:
  case AdapterKind::ReadNamedAttribute:
  case AdapterKind::WriteNamedAttribute:
  case AdapterKind::RaiseError:
  case AdapterKind::IsNone:
  case AdapterKind::IsExactInt:
  case AdapterKind::IsExactTuple:
  case AdapterKind::AsDouble:
  case AdapterKind::AsInt64:
  case AdapterKind::SequenceSize:
  case AdapterKind::SequenceItem:
  case AdapterKind::SequenceSnapshot:
  case AdapterKind::WriteList:
  case AdapterKind::ExactBoolean:
  case AdapterKind::WriteBoolean:
  case AdapterKind::WriteNumber:
  case AdapterKind::ReadNumber:
  case AdapterKind::CompactInteger:
  case AdapterKind::AcceptsBuiltin:
  case AdapterKind::RetainResult:
  case AdapterKind::NoneReference:
  case AdapterKind::WriteAddressCapsule:
  case AdapterKind::ReadAddressCapsule:
  case AdapterKind::UnicodeType:
  case AdapterKind::IntegerType:
  case AdapterKind::IndexReference:
  case AdapterKind::UTF8View:
  case AdapterKind::UTF8CString:
  case AdapterKind::WriteUTF8:
  case AdapterKind::WriteFilesystemUTF8:
  case AdapterKind::WriteBytes:
  case AdapterKind::WriteUTF16:
  case AdapterKind::EncodeUnicode:
  case AdapterKind::ReadCharacter:
  case AdapterKind::MakeBytes:
  case AdapterKind::MakeFloatByteArray:
  case AdapterKind::BytesView:
  case AdapterKind::BytesReference:
  case AdapterKind::DescriptorSlot:
  case AdapterKind::ConstructorError:
  case AdapterKind::SystemError:
  case AdapterKind::NativeErrorMessage:
  case AdapterKind::TypeMROReference:
  case AdapterKind::NativeRecordAddress:
  case AdapterKind::WeakReferenceTarget:
  case AdapterKind::NewWeakReference:
  case AdapterKind::OwnedTupleSize:
  case AdapterKind::OwnedTupleItem:
  case AdapterKind::NewExceptionType:
  case AdapterKind::NewDictionary:
  case AdapterKind::CopyDictionary:
  case AdapterKind::DictionaryItems:
  case AdapterKind::WriteDictionaryEntry:
  case AdapterKind::IsTypeReference:
  case AdapterKind::TypeModuleReference:
  case AdapterKind::ObjectModuleReference:
  case AdapterKind::ReplaceOwnedReference:
    return !hasProvenCPythonAdapter(Function);
  case AdapterKind::RegisteredBaseModule:
  case AdapterKind::ReferenceBorrow:
    // These helpers do not transfer the caller's claim. The ordinary call and
    // lifetime checks still apply to the validated interface.
    return !hasProvenCPythonAdapter(Function);
  default:
    return true;
  }
}

bool returnsBorrowedModuleState(const FunctionDecl &Function) {
  // A state lookup acquires no reference claim. Its lifetimebound parameter
  // is still processed by the ordinary argument and lifetime checks, and
  // the complete translation unit must prove the corresponding state slot.
  return adapterKind(Function) == AdapterKind::ModuleState &&
         hasProvenCPythonAdapter(Function);
}

static bool isSupportedEntry(const FunctionDecl &Function) {
  const SourceManager &SM = Function.getASTContext().getSourceManager();
  if (!Function.isExternC() || Function.isVariadic() ||
      !isCPythonPointer(Function.getReturnType(), SM, "_object"))
    return false;
  if (Function.getNumParams() == 0)
    return true;
  if (Function.getNumParams() != 2)
    return false;
  return isCPythonPointer(Function.getParamDecl(0)->getType(), SM, "_object") &&
         isCPythonPointer(Function.getParamDecl(1)->getType(), SM, "_object");
}

// Validate the full sequence before publishing any ownership facts. The
// attached-state check can fail only by aborting. Unmodeled calls and escapes
// are outside the proof. A proved result leaves its claim to the C ABI caller.
static void proveSequence(const FunctionDecl &Function,
                          llvm::SmallPtrSetImpl<const Expr *> &Operations,
                          const ReturnStmt **OwnedReturn = nullptr) {
  bool ReturnsOwned = declaresOwnedReturn(Function);
  if (ReturnsOwned ? !isSupportedEntry(Function) : !Function.getReturnType()->isVoidType())
    return;
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  if (!Body || Body->size() < 2)
    return;
  ClosedSequence(Function.getASTContext(), Body->size(), ReturnsOwned, OwnedReturn)
      .verify(*Body, Operations);
}

bool hasProvenOwnedReturn(const FunctionDecl &Function) {
  if (!declaresOwnedReturn(Function))
    return false;
  llvm::SmallPtrSet<const Expr *, 8> Operations;
  const ReturnStmt *Proven = nullptr;
  proveSequence(Function, Operations, &Proven);
  return Proven != nullptr;
}

bool hasIndependentClaimResult(const CallExpr &Call) {
  const FunctionDecl *Callee = Call.getDirectCallee();
  if (!Callee)
    return false;
  const ASTContext &Ctx = Callee->getASTContext();
  // These SDK slot IDs yield code addresses, independent of the storage used
  // to look them up. The slot proof separately tracks the owner's lifetime,
  // the exact function type and whether an eventual dispatch is permitted.
  StringRef Slot = cpythonSlotType(Call, Ctx);
  if (Slot == "descrgetfunc" || Slot == "descrsetfunc")
    return true;
  switch (operation(&Call, Ctx)) {
    case Operation::Scalar:
    case Operation::Unicode:
    case Operation::Retain:
    case Operation::RetainNullable:
      return true;
    default:
      break;
  }
  AdapterKind Kind = adapterKind(*Callee);
  if ((Kind == AdapterKind::CallOne || Kind == AdapterKind::MethodNoArgs ||
       Kind == AdapterKind::Allocate || Kind == AdapterKind::ReferenceRelease ||
       Kind == AdapterKind::NoneReference || Kind == AdapterKind::WriteAddressCapsule || Kind == AdapterKind::WriteBoolean ||
       Kind == AdapterKind::WriteNumber || Kind == AdapterKind::WriteUTF8 || Kind == AdapterKind::WriteFilesystemUTF8 ||
       Kind == AdapterKind::WriteUTF16 || Kind == AdapterKind::WriteBytes ||
       Kind == AdapterKind::WriteList || Kind == AdapterKind::ReadNamedAttribute ||
       Kind == AdapterKind::RetainResult) &&
      hasProvenCPythonAdapter(*Callee))
    return true;
  const auto *Method = dyn_cast<CXXMethodDecl>(Callee);
  if (!Method || !Method->getIdentifier() || Method->getName() != "release")
    return false;
  const auto *MemberCall = dyn_cast<CXXMemberCallExpr>(&Call);
  const Expr *Receiver = MemberCall ? MemberCall->getImplicitObjectArgument() : nullptr;
  return Receiver && isReferenceMethod(Method, Callee->getASTContext()) &&
         isReferenceOwner(Receiver->getType(), Callee->getASTContext());
}

namespace {

class SingleSpecUse : public RecursiveASTVisitor<SingleSpecUse> {
  const VarDecl &Spec;
  const DeclRefExpr &Allowed;

public:
  SingleSpecUse(const VarDecl &Spec, const DeclRefExpr &Allowed) : Spec(Spec), Allowed(Allowed) {}

  bool VisitDeclRefExpr(DeclRefExpr *Use) {
    return Use->getDecl() != &Spec || Use == &Allowed;
  }
};

class TypeRegistrationReturns : public RecursiveASTVisitor<TypeRegistrationReturns> {
  const Stmt *ClaimReturn;

public:
  explicit TypeRegistrationReturns(const Stmt *ClaimReturn) : ClaimReturn(ClaimReturn) {}

  bool VisitReturnStmt(ReturnStmt *Return) {
    const auto *Value = Return->getRetValue();
    return Return == ClaimReturn || (Value && isNullLiteral(Value));
  }
};

struct LocalTypeRegistration {
  const CallExpr *Create;
  const VarDecl *Owner;
};

std::optional<LocalTypeRegistration> proveLocalTypeRegistration(
    const FunctionDecl &Function, llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  if (!Body || Body->size() < 6)
    return std::nullopt;
  const auto &Ctx = Function.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const auto Items = Body->body_begin();
  const auto *Attached = attachmentCheck(Items[0], Ctx);
  const auto *NameStorage = localConstant(Items[3]);
  const auto *Spec = localVariable(Items[4]);
  const auto *Init = Spec && matchesTypeSpec(*Spec) ? initializedList(*Spec) : nullptr;
  if (!Attached || !NameStorage || NameStorage->getType()->isReferenceType() ||
      !Init || Init->getNumInits() != 5)
    return std::nullopt;

  const auto *Name = checkedCString(Init->getInit(0), NameStorage, Ctx);
  const auto *SlotReference = sdkSlotReference(Init->getInit(4));
  const auto *Slots = SlotReference ? dyn_cast<VarDecl>(SlotReference->getDecl()) : nullptr;
  llvm::SmallPtrSet<const DeclRefExpr *, 8> TableReferences;
  const auto *Array = Slots ? Ctx.getAsConstantArrayType(Slots->getType()) : nullptr;
  APValue IntegerValue;
  // The legacy slot proof accepts a type token only if it names a static
  // identity. A token that preserves the address of this spec cannot pass.
  if (!Name || !Array || sdkRecordName(Array->getElementType(), SM) != "PyType_Slot" ||
      !Init->getInit(1)->isCXX11ConstantExpr(Ctx, IntegerValue) ||
      !Init->getInit(2)->isCXX11ConstantExpr(Ctx, IntegerValue) ||
      !Init->getInit(3)->isCXX11ConstantExpr(Ctx, IntegerValue) ||
      !proveCPythonStaticTable(*Slots, TableReferences) ||
      !membersFitTypeSpec(*Init->getInit(1), *Init->getInit(4), Function.getASTContext()))
    return std::nullopt;

  unsigned OwnerIndex = 5;
  if (const auto *Discard = dyn_cast<CStyleCastExpr>(Items[5]);
      Discard && Discard->getCastKind() == CK_ToVoid &&
      isa_and_nonnull<ParmVarDecl>(directVariable(Discard->getSubExpr())))
    ++OwnerIndex;
  const auto *Owner = Body->size() > OwnerIndex ? localVariable(Items[OwnerIndex]) : nullptr;
  const auto *Adopt = Owner && Owner->getInit()
      ? dyn_cast<CXXConstructExpr>(Owner->getInit()->IgnoreImplicit()) : nullptr;
  const auto *Create = Adopt && Adopt->getNumArgs() == 1 ? directCall(Adopt->getArg(0)) : nullptr;
  const auto Position = Create ? typeSpecAPIPosition(*Create) : std::nullopt;
  if (!Position || *Position == 0 || *Position >= Create->getNumArgs() ||
      !isCPythonPointer(Create->getType(), SM, "_object") ||
      !isProvenOwner(*Adopt->getConstructor()->getParent()) ||
      ownerMethod(*Adopt->getConstructor(), Create->getType()) != OwnerMethod::Adopt)
    return std::nullopt;
  const auto *Address = addressExpression(Create->getArg(*Position));
  const auto *Use = Address ? dyn_cast<DeclRefExpr>(Address->getSubExpr()->IgnoreParenImpCasts()) : nullptr;
  if (!Use || Use->getDecl() != Spec || !SingleSpecUse(*Spec, *Use).TraverseStmt(Function.getBody()))
    return std::nullopt;

  const Expr *Proof[] = {Attached, Name, Init, Adopt, Address, Create};
  Operations.insert(std::begin(Proof), std::end(Proof));
  return LocalTypeRegistration{Create, Owner};
}

const CXXMemberCallExpr *proveRegisteredTypeReturn(
    const FunctionDecl &Function, llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  const auto &SM = Function.getASTContext().getSourceManager();
  if (!Body || Body->size() < 7 || !isCPythonPointer(Function.getReturnType(), SM, "_object"))
    return nullptr;
  const auto *Release = dyn_cast_or_null<CXXMemberCallExpr>(directCall(returnedValue(Body->body_back())));
  const auto *Method = Release ? Release->getMethodDecl() : nullptr;
  if (!Method || ownerMethod(*Method, Function.getReturnType()) != OwnerMethod::Release ||
      !TypeRegistrationReturns(Body->body_back()).TraverseStmt(Function.getBody()))
    return nullptr;

  const auto Registration = proveLocalTypeRegistration(Function, Operations);
  if (!Registration || directVariable(Release->getImplicitObjectArgument()) != Registration->Owner)
    return nullptr;
  Operations.insert(Release);
  return Release;
}

} // namespace

bool provesIndependentClaimResult(const FunctionDecl &Function,
                                  const CallExpr &Call) {
  llvm::SmallPtrSet<const Expr *, 8> Operations;
  if (declaresFastcallEntry(Function) && isa<CXXMemberCallExpr>(Call) &&
      proveFastcallEntry(Function, Operations) && Operations.contains(&Call))
    return true;
  if (declaresConstructorSlot(Function) &&
      proveConstructorSlotReturns(Function, Operations) && Operations.contains(&Call))
    return true;
  if (typeSpecAPIPosition(Call)) {
    if (const auto Registration = proveLocalTypeRegistration(Function, Operations))
      return Registration->Create == &Call;
  }
  if (proveRegisteredTypeReturn(Function, Operations) == &Call)
    return true;
  if (const auto *Callee = Call.getDirectCallee();
      Callee && proveRegisteredTypeReturn(*Callee, Operations))
    return true;
  const AdapterKind Kind = adapterKind(Function);
  const auto *Body = Kind == AdapterKind::WriteList ? dyn_cast_or_null<CompoundStmt>(Function.getBody()) : nullptr;
  const bool CompletedList = Body && Body->size() == 6 && directCall(returnedValue(Body->body_back())) == &Call;
  if ((Kind == AdapterKind::NoneReference || Kind == AdapterKind::WriteAddressCapsule || Kind == AdapterKind::WriteBoolean ||
       (Kind == AdapterKind::WriteNumber && operation(&Call, Function.getASTContext()) == Operation::Scalar) ||
       (Kind == AdapterKind::RetainResult && operation(&Call, Function.getASTContext()) == Operation::Retain) ||
       CompletedList ||
       (Kind == AdapterKind::WriteUTF8 && fromCPython(Call, Function.getASTContext(), "unicodeobject.h") &&
        Call.getDirectCallee()->getName() == "PyUnicode_FromStringAndSize") ||
       (Kind == AdapterKind::WriteFilesystemUTF8 && fromCPython(Call, Function.getASTContext(), "unicodeobject.h") &&
        Call.getDirectCallee()->getName() == "PyUnicode_DecodeUTF8") ||
       (Kind == AdapterKind::WriteUTF16 && fromCPython(Call, Function.getASTContext(), "unicodeobject.h") &&
        Call.getDirectCallee()->getName() == "PyUnicode_DecodeUTF16") ||
       (Kind == AdapterKind::WriteList && fromCPython(Call, Function.getASTContext(), "listobject.h") &&
        Call.getDirectCallee()->getName() == "PyList_New") ||
       (Kind == AdapterKind::NewDictionary && fromCPython(Call, Function.getASTContext(), "dictobject.h") &&
        Call.getDirectCallee()->getName() == "PyDict_New") ||
       (Kind == AdapterKind::CopyDictionary && fromCPython(Call, Function.getASTContext(), "dictobject.h") &&
        Call.getDirectCallee()->getName() == "PyDict_Copy") ||
       (Kind == AdapterKind::NewWeakReference && fromCPython(Call, Function.getASTContext(), "weakrefobject.h") &&
        Call.getDirectCallee()->getName() == "PyWeakref_NewRef") ||
       (Kind == AdapterKind::DictionaryItems && fromCPython(Call, Function.getASTContext(), "dictobject.h") &&
        Call.getDirectCallee()->getName() == "PyDict_Items") ||
       (Kind == AdapterKind::NewExceptionType && fromCPython(Call, Function.getASTContext(), "pyerrors.h") &&
        Call.getDirectCallee()->getName() == "PyErr_NewExceptionWithDoc") ||
       ((Kind == AdapterKind::ReadNamedAttribute || Kind == AdapterKind::TypeMROReference) &&
        fromCPython(Call, Function.getASTContext(), "object.h") &&
        Call.getDirectCallee()->getName() == "PyObject_GetAttrString")) &&
      isCPythonPointer(Call.getType(), Function.getASTContext().getSourceManager(), "_object"))
    return proveAdapter(Function, Operations) && Operations.contains(&Call);
  if (const auto *Callee = Call.getDirectCallee();
      Callee && (adapterKind(*Callee) == AdapterKind::CopyDictionary ||
                 adapterKind(*Callee) == AdapterKind::DictionaryItems ||
                 adapterKind(*Callee) == AdapterKind::NewWeakReference))
    return hasProvenCPythonAdapter(*Callee);
  if (!hasIndependentClaimResult(Call))
    return false;
  // The list proof builds and fills a new list before releasing its claim.
  // Its callback cannot borrow that unpublished list or its storage; the
  // call's result therefore carries no loan from the callback argument.
  const auto Target = adapterKind(*Call.getDirectCallee());
  if (Target == AdapterKind::WriteList || Target == AdapterKind::RetainResult)
    return true;
  if (Kind == AdapterKind::DescriptorSlot) {
    const auto *DescriptorBody = dyn_cast_or_null<CompoundStmt>(Function.getBody());
    return DescriptorBody && proveDescriptorSlot(Function, *DescriptorBody, Operations) &&
           Operations.contains(&Call);
  }
  proveSequence(Function, Operations);
  return Operations.contains(&Call);
}

namespace {

bool isBufferDescription(QualType Type, const SourceManager &SM) {
  const auto *Record = Type->getAsRecordDecl();
  const auto *Name = Record ? Record->getTypedefNameForAnonDecl() : nullptr;
  return Name && Name->getName() == "Py_buffer" &&
         inCPythonHeaders(SM, Name->getLocation(), "pybuffer.h") &&
         inCPythonHeaders(SM, Record->getLocation(), "pybuffer.h");
}

bool exactCurrentInterpreter(const CallExpr *Call, const ASTContext &Ctx,
                             llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  if (!Call || Call->getNumArgs() != 1 || !fromCPython(*Call, Ctx, "pystate.h") ||
      Call->getDirectCallee()->getName() != "PyThreadState_GetInterpreter" ||
      !isCPythonPointer(Call->getType(), Ctx.getSourceManager(), "_is"))
    return false;
  const auto *Thread = directCall(Call->getArg(0));
  if (operation(Thread, Ctx) != Operation::AttachCheck)
    return false;
  Operations.insert(Thread);
  Operations.insert(Call);
  return true;
}

struct BufferFields {
  const FieldDecl *Buffer;
  const FieldDecl *Interpreter;
  const FieldDecl *Flags;
  const InitListExpr *InitialBuffer;
};

bool declaresMemoryviewInput(const CXXRecordDecl &Record) {
  return hasMarker(Record, "safe_cxx.cpython.memoryview_input");
}

std::optional<BufferFields> bufferFields(const CXXRecordDecl &Record, bool VerifyInitializer = true) {
  const auto *Definition = Record.getDefinition();
  if (!Definition || !declaresBufferExport(*Definition) ||
      !Definition->hasAttr<FinalAttr>() || Definition->isUnion() || Definition->getNumBases() ||
      Definition->friend_begin() != Definition->friend_end())
    return std::nullopt;
  llvm::SmallVector<const FieldDecl *, 3> Fields;
  for (const auto *Field : Definition->fields()) {
    if (Field->getAccess() != AS_private || Field->isMutable() || Field->getType().isVolatileQualified())
      return std::nullopt;
    Fields.push_back(Field);
  }
  const auto &SM = Definition->getASTContext().getSourceManager();
  const bool Memoryview = declaresMemoryviewInput(*Definition);
  if (Fields.size() != (Memoryview ? 2 : 3) || Fields[0]->getType().hasQualifiers() || Fields[1]->getType().hasQualifiers() ||
      !isBufferDescription(Fields[0]->getType(), SM) || !isCPythonPointer(Fields[1]->getType(), SM, "_is") ||
      !Fields[0]->hasInClassInitializer() || !Fields[1]->hasInClassInitializer())
    return std::nullopt;
  const auto *Flags = Memoryview ? nullptr : Fields[2];
  if (Flags && !Definition->getASTContext().hasSameType(Flags->getType(), Definition->getASTContext().IntTy.withConst()))
    return std::nullopt;
  if (!VerifyInitializer)
    return BufferFields{Fields[0], Fields[1], Flags, nullptr};
  if (!isNullLiteral(Fields[1]->getInClassInitializer()))
    return std::nullopt;
  const auto *Initializer = Fields[0]->getInClassInitializer();
  const auto *List = Initializer ? dyn_cast<InitListExpr>(Initializer->IgnoreImplicit()) : nullptr;
  const auto *Written = List && List->isSemanticForm() && List->getSyntacticForm()
                            ? List->getSyntacticForm() : List;
  if (!Written || Written->getNumInits())
    return std::nullopt;
  const auto *Semantic = List->isSemanticForm() ? List : List->getSemanticForm();
  if (!Semantic)
    return std::nullopt;
  return BufferFields{Fields[0], Fields[1], Flags, Semantic};
}

const BinaryOperator *bufferGuard(const Stmt *Item) {
  return dyn_cast_or_null<BinaryOperator>(simpleGuardCondition(dyn_cast<IfStmt>(Item)));
}

bool acquireBuffer(const CXXConstructorDecl &Ctor, const BufferFields &Fields,
                   llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Ctor.getBody());
  if (!Body || Body->size() != 4 || Ctor.getNumParams() != 2 ||
      !Ctor.getParamDecl(1)->getType()->isSpecificBuiltinType(BuiltinType::Int) ||
      Ctor.getNumCtorInitializers() != 3)
    return false;
  for (const auto *Init : Ctor.inits()) {
    if (Init->getMember() == Fields.Flags) {
      if (!Init->isWritten() || directVariable(Init->getInit()) != Ctor.getParamDecl(1))
        return false;
    } else if (Init->isWritten()) {
      return false;
    }
  }
  auto Items = Body->body_begin();
  const auto &Ctx = Ctor.getASTContext();
  const auto *Object = localConstant(Items[0]);
  const auto *Owner = Ctor.getParamDecl(0);
  const auto *OwnerRecord = Owner->getType().getNonReferenceType()->getAsCXXRecordDecl();
  const auto *OwnerDefinition = OwnerRecord ? OwnerRecord->getDefinition() : nullptr;
  if (!Object || !OwnerDefinition || OwnerDefinition->field_empty() ||
      std::next(OwnerDefinition->field_begin()) != OwnerDefinition->field_end() ||
      !isCPythonPointer(Object->getType(), Ctx.getSourceManager(), "_object"))
    return false;
  const auto *Get = checkedCarrierRead(*Object, *Owner, *OwnerRecord);
  const auto *Assignment = dyn_cast<BinaryOperator>(Items[2]);
  if (!Get || !nullClaimThrows(Items[1], Object) || !Assignment ||
      Assignment->getOpcode() != BO_Assign || !namesStorage(Assignment->getLHS(), *Fields.Interpreter) ||
      !exactCurrentInterpreter(directCall(Assignment->getRHS()), Ctx, Operations))
    return false;
  const auto *Test = bufferGuard(Items[3]);
  const auto *Guard = dyn_cast<IfStmt>(Items[3]);
  const auto *Call = Test ? directCall(Test->getLHS()) : nullptr;
  const auto *FailureExpr = Guard ? dyn_cast<Expr>(Guard->getThen()) : nullptr;
  const auto *Failure = FailureExpr ? dyn_cast<CXXThrowExpr>(FailureExpr->IgnoreImplicit()) : nullptr;
  if (!Test || Test->getOpcode() != BO_LT || !isInteger(Test->getRHS(), 0) ||
      !Call || Call->getNumArgs() != 3 || !fromCPython(*Call, Ctx, "pybuffer.h") ||
      Call->getDirectCallee()->getName() != "PyObject_GetBuffer" ||
      directVariable(Call->getArg(0)) != Object || directVariable(Call->getArg(2)) != Ctor.getParamDecl(1) ||
      !Failure || !Failure->getSubExpr())
    return false;
  const auto *Slot = addressExpression(Call->getArg(1));
  if (!Slot || !namesStorage(Slot->getSubExpr(), *Fields.Buffer))
    return false;
  Operations.insert(Fields.InitialBuffer);
  Operations.insert(Get);
  Operations.insert(Slot);
  Operations.insert(Call);
  return true;
}

bool releaseBuffer(const CXXDestructorDecl &Dtor, const BufferFields &Fields,
                   llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Dtor.getBody());
  const bool Memoryview = !Fields.Flags;
  if (!Body || Body->size() != (Memoryview ? 3 : 2))
    return false;
  auto Items = Body->body_begin();
  if (Memoryview) {
    const auto *Empty = dyn_cast<IfStmt>(Items[0]);
    const auto *Test = bufferGuard(Items[0]);
    const auto *Skip = Empty ? dyn_cast<ReturnStmt>(Empty->getThen()) : nullptr;
    if (!Test || Test->getOpcode() != BO_EQ || !namesStorage(Test->getLHS(), *Fields.Interpreter) ||
        !isNullLiteral(Test->getRHS()) || !Skip || Skip->getRetValue())
      return false;
    ++Items;
  }
  const auto &Ctx = Dtor.getASTContext();
  const auto *Guard = dyn_cast<IfStmt>(*Items);
  const auto *Test = bufferGuard(*Items);
  const auto *Terminate = Guard ? directCall(Guard->getThen()) : nullptr;
  const auto *Call = directCall(Body->body_back());
  if (!Test || Test->getOpcode() != BO_NE || !namesStorage(Test->getRHS(), *Fields.Interpreter) ||
      !exactCurrentInterpreter(directCall(Test->getLHS()), Ctx, Operations) || !isTerminatingCall(Terminate, Ctx) ||
      !Call || Call->getNumArgs() != 1 || !fromCPython(*Call, Ctx, "pybuffer.h") ||
      Call->getDirectCallee()->getName() != "PyBuffer_Release")
    return false;
  const auto *Slot = addressExpression(Call->getArg(0));
  if (!Slot || !namesStorage(Slot->getSubExpr(), *Fields.Buffer))
    return false;
  Operations.insert(Terminate);
  Operations.insert(Slot);
  Operations.insert(Call);
  return true;
}

bool bindsBufferReceiver(const CXXMethodDecl &Method) {
  const auto *Info = Method.getTypeSourceInfo();
  if (!Info)
    return false;
  for (TypeLoc Location = Info->getTypeLoc(); auto Attr = Location.getAsAdjusted<AttributedTypeLoc>();
       Location = Attr.getModifiedLoc())
    if (const auto *Lifetime = Attr.getAttrAs<LifetimeBoundAttr>(); Lifetime && !Lifetime->isImplicit())
      return true;
  return false;
}

StringRef bufferMetadataField(const CXXMethodDecl &Method) {
  if (!Method.getIdentifier())
    return {};
  const auto Name = Method.getName();
  if (Name == "dimensions")
    return "shape";
  if (Name == "strides" || Name == "format")
    return Name;
  return {};
}

bool namesBufferField(const Expr *Expression, const FieldDecl &Storage, StringRef Name) {
  const auto *Member = Expression ? dyn_cast<MemberExpr>(Expression->IgnoreParenImpCasts()) : nullptr;
  const auto *Field = Member ? dyn_cast<FieldDecl>(Member->getMemberDecl()) : nullptr;
  return Field && Field->getIdentifier() && Field->getName() == Name &&
         Field->getParent()->getCanonicalDecl() == Storage.getType()->getAsRecordDecl()->getCanonicalDecl() &&
         namesStorage(Member->getBase(), Storage);
}

const CXXConstructExpr *bufferMetadataResult(const Stmt *Item) {
  const auto *Value = returnedValue(Item);
  const auto *Expression = Value ? Value->IgnoreImplicit() : nullptr;
  if (const auto *Cast = dyn_cast_or_null<CXXFunctionalCastExpr>(Expression))
    Expression = Cast->getSubExpr()->IgnoreImplicit();
  return dyn_cast_or_null<CXXConstructExpr>(Expression);
}

bool proveBufferMetadata(const CXXMethodDecl &Method, const BufferFields &Fields,
                         llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto Name = bufferMetadataField(Method);
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Method.getBody());
  if (Name.empty() || !Body || Body->size() != 2 || !Method.isConst() || Method.isVirtual() ||
      Method.getNumParams() || !bindsBufferReceiver(Method))
    return false;
  const auto &Ctx = Method.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const bool Format = Name == "format";
  const auto *View = systemStdType(Method.getReturnType(), Format ? "basic_string_view" : "span", SM);
  const auto *Guard = dyn_cast<IfStmt>(Body->body_front());
  const auto *Test = bufferGuard(Body->body_front());
  const auto *Empty = Guard ? bufferMetadataResult(Guard->getThen()) : nullptr;
  const auto *Result = bufferMetadataResult(Body->body_back());
  if (!View || !Test || !Empty || Empty->getNumArgs() || !Result || Result->getNumArgs() != (Format ? 1 : 2) ||
      Empty->getConstructor()->getParent()->getCanonicalDecl() != View->getCanonicalDecl() ||
      Result->getConstructor()->getParent()->getCanonicalDecl() != View->getCanonicalDecl() ||
      !namesBufferField(Result->getArg(0), *Fields.Buffer, Name))
    return false;
  const auto &Args = View->getTemplateArgs();
  if (Args.size() != 2 || Args[0].getKind() != TemplateArgument::Type)
    return false;
  const auto *Null = Test;
  if (Format) {
    if (!Ctx.hasSameType(Args[0].getAsType(), Ctx.CharTy) || Args[1].getKind() != TemplateArgument::Type ||
        !isStandardCharTraits(Args[1].getAsType(), Ctx))
      return false;
  } else {
    if (Test->getOpcode() != BO_LOr || Args[1].getKind() != TemplateArgument::Integral ||
        !Args[1].getAsIntegral().isAllOnes())
      return false;
    Null = dyn_cast<BinaryOperator>(Test->getRHS()->IgnoreParenImpCasts());
    const auto *Bounds = dyn_cast<BinaryOperator>(Test->getLHS()->IgnoreParenImpCasts());
    const auto *NonPositive = Bounds ? dyn_cast<BinaryOperator>(Bounds->getLHS()->IgnoreParenImpCasts()) : nullptr;
    const auto *Oversized = Bounds ? dyn_cast<BinaryOperator>(Bounds->getRHS()->IgnoreParenImpCasts()) : nullptr;
    const auto *Size = dyn_cast<CXXStaticCastExpr>(Result->getArg(1)->IgnoreParenImpCasts());
    const auto *Data = Result->getArg(0)->getType()->getAs<PointerType>();
    if (!Bounds || Bounds->getOpcode() != BO_LOr || !NonPositive || NonPositive->getOpcode() != BO_LE ||
        !namesBufferField(NonPositive->getLHS(), *Fields.Buffer, "ndim") || !isInteger(NonPositive->getRHS(), 0) ||
        !Oversized || Oversized->getOpcode() != BO_GT || !isInteger(Oversized->getRHS(), 64) ||
        !namesBufferField(Oversized->getLHS(), *Fields.Buffer, "ndim") ||
        !Size || !Ctx.hasSameType(Size->getType(), Ctx.getSizeType()) ||
        !namesBufferField(Size->getSubExpr(), *Fields.Buffer, "ndim") || !Data ||
        !Ctx.hasSameType(Args[0].getAsType(), Data->getPointeeType().withConst()))
      return false;
  }
  if (!Null || Null->getOpcode() != BO_EQ || !namesBufferField(Null->getLHS(), *Fields.Buffer, Name) ||
      !isNullLiteral(Null->getRHS()))
    return false;
  Operations.insert(Result);
  Operations.insert(Result->getArg(0)->IgnoreParenImpCasts());
  return true;
}

bool matchesBufferConstant(const Expr *Value, unsigned Expected, const ASTContext &Ctx) {
  Expr::EvalResult Result;
  return Value && Value->EvaluateAsInt(Result, Ctx) && Result.Val.getInt() == Expected;
}

bool raisesBufferError(const Stmt *Item) {
  const auto *Guard = dyn_cast<IfStmt>(Item);
  const auto *Failure = Guard ? directCall(Guard->getThen()) : nullptr;
  const auto *Callee = Failure ? Failure->getDirectCallee() : nullptr;
  return Callee && Callee->isNoReturn() && adapterKind(*Callee) == AdapterKind::RaiseError &&
         hasProvenCPythonAdapter(*Callee);
}

bool bufferSpanTypes(QualType Return, bool Writable, const ASTContext &Ctx,
                     const ClassTemplateSpecializationDecl *&View, QualType &Element) {
  const auto &SM = Ctx.getSourceManager();
  View = systemStdType(Return, "span", SM);
  if (!View)
    return false;
  const auto &Args = View->getTemplateArgs();
  if (Args.size() != 2 || Args[0].getKind() != TemplateArgument::Type ||
      Args[1].getKind() != TemplateArgument::Integral || !Args[1].getAsIntegral().isAllOnes())
    return false;
  Element = Args[0].getAsType();
  const auto *Enum = Element->getAs<EnumType>();
  const auto *Decl = Enum ? Enum->getDecl() : nullptr;
  return Decl && Decl->getName() == "byte" && Decl->isInStdNamespace() && SM.isInSystemHeader(Decl->getLocation()) &&
         !Element.isVolatileQualified() && !Element.isRestrictQualified() && Element.isConstQualified() != Writable;
}

bool proveBufferByteSpan(const Stmt *Statement, const FieldDecl &Storage,
                         const ClassTemplateSpecializationDecl &View, QualType Element,
                         StringRef LengthName, const ASTContext &Ctx,
                         llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Result = bufferMetadataResult(Statement);
  if (!Result || Result->getNumArgs() != 2 ||
      Result->getConstructor()->getParent()->getCanonicalDecl() != View.getCanonicalDecl())
    return false;
  const auto *Data = dyn_cast<CXXStaticCastExpr>(Result->getArg(0)->IgnoreParenImpCasts());
  if (!Data || !Ctx.hasSameType(Data->getType(), Ctx.getPointerType(Element)) ||
      !namesBufferField(Data->getSubExpr(), Storage, "buf"))
    return false;
  if (LengthName.empty()) {
    if (!isInteger(Result->getArg(1), 0))
      return false;
  } else {
    const auto *Length = dyn_cast<CXXStaticCastExpr>(Result->getArg(1)->IgnoreParenImpCasts());
    if (!Length || !Ctx.hasSameType(Length->getType(), Ctx.getSizeType()) ||
        !namesBufferField(Length->getSubExpr(), Storage, LengthName))
      return false;
  }
  Operations.insert(Data);
  Operations.insert(Result);
  return true;
}

bool proveContiguousBufferBytes(const CXXMethodDecl &Method, const BufferFields &Fields,
                                llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  if (!Method.getIdentifier() || Method.getNumParams() || Method.isVirtual() || !bindsBufferReceiver(Method))
    return false;
  const auto Name = Method.getName();
  const bool Writable = Name == "writable_bytes";
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Method.getBody());
  if ((Name != "contiguous_bytes" && !Writable) || !Method.isConst() ||
      !Body || Body->size() != (Writable ? 5 : 3))
    return false;
  const auto &Ctx = Method.getASTContext();
  const ClassTemplateSpecializationDecl *View = nullptr;
  QualType Element;
  if (!bufferSpanTypes(Method.getReturnType(), Writable, Ctx, View, Element))
    return false;

  auto Items = Body->body_begin();
  const auto *Mask = Writable ? localConstant(*Items++) : nullptr;
  const auto *Flags = bufferGuard(*Items);
  const auto *Masked = Flags ? dyn_cast<BinaryOperator>(Flags->getLHS()->IgnoreParenImpCasts()) : nullptr;
  constexpr unsigned Contiguous = 0x38, ContiguousWrite = 0x39;
  if (!Flags || Flags->getOpcode() != BO_NE || !Masked || Masked->getOpcode() != BO_And ||
      !namesStorage(Masked->getLHS(), *Fields.Flags) || !raisesBufferError(*Items++) ||
      (Writable ? (!Mask || !Mask->isConstexpr() || !matchesBufferConstant(Mask->getInit(), ContiguousWrite, Ctx) ||
                   directVariable(Masked->getRHS()) != Mask || directVariable(Flags->getRHS()) != Mask)
                : (!matchesBufferConstant(Masked->getRHS(), Contiguous, Ctx) ||
                   !matchesBufferConstant(Flags->getRHS(), Contiguous, Ctx))))
    return false;
  if (Writable) {
    const auto *ReadOnly = bufferGuard(*Items);
    if (!ReadOnly || ReadOnly->getOpcode() != BO_NE || !namesBufferField(ReadOnly->getLHS(), *Fields.Buffer, "readonly") ||
        !isInteger(ReadOnly->getRHS(), 0) || !raisesBufferError(*Items++))
      return false;
  }
  const auto *Invalid = bufferGuard(*Items);
  if (!Invalid || Invalid->getOpcode() != BO_LOr || !raisesBufferError(*Items++))
    return false;
  const auto *Negative = dyn_cast<BinaryOperator>(Invalid->getLHS()->IgnoreParenImpCasts());
  const auto *Missing = dyn_cast<BinaryOperator>(Invalid->getRHS()->IgnoreParenImpCasts());
  const auto *Nonempty = Missing ? dyn_cast<BinaryOperator>(Missing->getLHS()->IgnoreParenImpCasts()) : nullptr;
  const auto *Null = Missing ? dyn_cast<BinaryOperator>(Missing->getRHS()->IgnoreParenImpCasts()) : nullptr;
  if (!Negative || Negative->getOpcode() != BO_LT || !namesBufferField(Negative->getLHS(), *Fields.Buffer, "len") ||
      !isInteger(Negative->getRHS(), 0) || !Missing || Missing->getOpcode() != BO_LAnd ||
      !Nonempty || Nonempty->getOpcode() != BO_GT || !namesBufferField(Nonempty->getLHS(), *Fields.Buffer, "len") ||
      !isInteger(Nonempty->getRHS(), 0) || !Null || Null->getOpcode() != BO_EQ ||
      !namesBufferField(Null->getLHS(), *Fields.Buffer, "buf") || !isNullLiteral(Null->getRHS()))
    return false;

  return proveBufferByteSpan(*Items, *Fields.Buffer, *View, Element, "len", Ctx, Operations);
}

const BinaryOperator *bufferComparison(const Expr *Expression, BinaryOperatorKind Opcode) {
  const auto *Op = Expression ? dyn_cast<BinaryOperator>(Expression->IgnoreParenImpCasts()) : nullptr;
  return Op && Op->getOpcode() == Opcode ? Op : nullptr;
}

void bufferDisjunction(const Expr *Expression, llvm::SmallVectorImpl<const Expr *> &Terms) {
  if (const auto *Or = bufferComparison(Expression, BO_LOr)) {
    bufferDisjunction(Or->getLHS(), Terms);
    bufferDisjunction(Or->getRHS(), Terms);
  } else if (Expression) {
    Terms.push_back(Expression);
  }
}

bool bufferFieldConstant(const Expr *Expression, BinaryOperatorKind Opcode, const FieldDecl &Storage,
                         StringRef Name, unsigned Value) {
  const auto *Op = bufferComparison(Expression, Opcode);
  return Op && namesBufferField(Op->getLHS(), Storage, Name) && isInteger(Op->getRHS(), Value);
}

bool bufferVarConstant(const Expr *Expression, BinaryOperatorKind Opcode, const VarDecl *Variable,
                       unsigned Value) {
  const auto *Op = bufferComparison(Expression, Opcode);
  return Op && directVariable(Op->getLHS()) == Variable && isInteger(Op->getRHS(), Value);
}

bool bufferExtremum(const Expr *Expression, QualType Width, bool Minimum, const ASTContext &Ctx) {
  Expr::EvalResult Value;
  if (!Expression || !Ctx.hasSameUnqualifiedType(Width, Expression->getType()) ||
      !Expression->EvaluateAsInt(Value, Ctx))
    return false;
  const auto &Int = Value.Val.getInt();
  return Int.isSigned() && (Minimum ? Int.isMinSignedValue() : Int.isMaxSignedValue());
}

const CXXMemberCallExpr *bufferContainerMember(const Expr *Expression, const VarDecl &Container,
                                            StringRef Name, const SourceManager &SM) {
  const auto *Call = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Expression));
  const auto *Method = Call ? Call->getMethodDecl() : nullptr;
  const auto *Record = Container.getType()->getAsCXXRecordDecl();
  return Method && Record && Method->getIdentifier() && Method->getName() == Name &&
                 Method->getParent()->getCanonicalDecl() == Record->getCanonicalDecl() &&
                 SM.isInSystemHeader(Method->getLocation()) && Call->getNumArgs() == 0 &&
                 directVariable(Call->getImplicitObjectArgument()) == &Container ? Call : nullptr;
}

bool bufferIndex(const Expr *Expression, const VarDecl &Container, const VarDecl &Axis,
                 const SourceManager &SM) {
  const auto *Call = dyn_cast_or_null<CXXOperatorCallExpr>(directCall(Expression));
  const auto *Method = Call ? dyn_cast_or_null<CXXMethodDecl>(Call->getDirectCallee()) : nullptr;
  const auto *Record = Container.getType()->getAsCXXRecordDecl();
  return Method && Record && Method->getParent()->getCanonicalDecl() == Record->getCanonicalDecl() &&
         SM.isInSystemHeader(Method->getLocation()) && Call->getOperator() == OO_Subscript &&
         Call->getNumArgs() == 2 && directVariable(Call->getArg(0)) == &Container &&
         directVariable(Call->getArg(1)) == &Axis;
}

bool bufferMetadataLocal(const VarDecl &Variable, const CXXMethodDecl &Method, const BufferFields &Fields,
                         StringRef Name) {
  const auto *Call = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Variable.getInit()));
  const auto *Get = Call ? Call->getMethodDecl() : nullptr;
  llvm::SmallPtrSet<const Expr *, 4> Operations;
  return Get && Get->getParent()->getCanonicalDecl() == Method.getParent()->getCanonicalDecl() &&
         Get->getIdentifier() && Get->getName() == Name && Call->getNumArgs() == 0 &&
         isa<CXXThisExpr>(Call->getImplicitObjectArgument()->IgnoreParenImpCasts()) &&
         proveBufferMetadata(*Get, Fields, Operations);
}

bool bufferRankGuard(const Stmt *Item, const FieldDecl &Storage, const VarDecl &Indices,
                     const VarDecl &Shape, const VarDecl &Strides, const ASTContext &Ctx) {
  llvm::SmallVector<const Expr *, 5> Terms;
  bufferDisjunction(simpleGuardCondition(dyn_cast<IfStmt>(Item)), Terms);
  if (Terms.size() != 5 || !raisesBufferError(Item) ||
      !bufferFieldConstant(Terms[0], BO_LT, Storage, "ndim", 0) ||
      !bufferFieldConstant(Terms[1], BO_GT, Storage, "ndim", 64))
    return false;
  const auto &SM = Ctx.getSourceManager();
  const auto *Rank = bufferComparison(Terms[2], BO_NE);
  const auto *Cast = Rank ? dyn_cast<CXXStaticCastExpr>(Rank->getLHS()->IgnoreParenImpCasts()) : nullptr;
  const auto *DimensionCount = bufferComparison(Terms[3], BO_NE);
  const auto *StrideCount = bufferComparison(Terms[4], BO_NE);
  return Cast && Ctx.hasSameType(Cast->getType(), Ctx.getSizeType()) &&
         namesBufferField(Cast->getSubExpr(), Storage, "ndim") &&
         bufferContainerMember(Rank->getRHS(), Indices, "size", SM) &&
         DimensionCount && bufferContainerMember(DimensionCount->getLHS(), Shape, "size", SM) &&
         bufferContainerMember(DimensionCount->getRHS(), Indices, "size", SM) &&
         StrideCount && bufferContainerMember(StrideCount->getLHS(), Strides, "size", SM) &&
         bufferContainerMember(StrideCount->getRHS(), Indices, "size", SM);
}

bool bufferDirectGuard(const Stmt *Item, const FieldDecl &Storage) {
  llvm::SmallVector<const Expr *, 4> Terms;
  bufferDisjunction(simpleGuardCondition(dyn_cast<IfStmt>(Item)), Terms);
  if (Terms.size() != 4 || !raisesBufferError(Item))
    return false;
  const auto *Indirect = bufferComparison(Terms[0], BO_NE);
  const auto *Null = bufferComparison(Terms[1], BO_EQ);
  const auto *Short = bufferComparison(Terms[3], BO_LT);
  return Indirect && namesBufferField(Indirect->getLHS(), Storage, "suboffsets") &&
         isNullLiteral(Indirect->getRHS()) && Null && namesBufferField(Null->getLHS(), Storage, "buf") &&
         isNullLiteral(Null->getRHS()) && bufferFieldConstant(Terms[2], BO_LE, Storage, "itemsize", 0) &&
         Short && namesBufferField(Short->getLHS(), Storage, "len") &&
         namesBufferField(Short->getRHS(), Storage, "itemsize");
}

bool bufferOffsetBudget(const FunctionDecl &Fn, QualType Width) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Fn.getBody());
  const auto &Ctx = Fn.getASTContext();
  if (!Body || Body->size() != 5 || Fn.getNumParams() != 3 ||
      !Ctx.hasSameType(Fn.getParamDecl(0)->getType(), Ctx.getLValueReferenceType(Width)) ||
      !Ctx.hasSameType(Fn.getParamDecl(1)->getType(), Width) ||
      !Ctx.hasSameType(Fn.getParamDecl(2)->getType(), Width))
    return false;
  const auto *Remaining = Fn.getParamDecl(0);
  const auto *Count = Fn.getParamDecl(1);
  const auto *Stride = Fn.getParamDecl(2);
  const auto Items = Body->body_begin();
  const auto *Empty = bufferGuard(Items[0]);
  const auto *Early = dyn_cast<IfStmt>(Items[0]);
  const auto *Return = Early ? dyn_cast<ReturnStmt>(Early->getThen()) : nullptr;
  if (!Empty || Empty->getOpcode() != BO_LOr || !Return || Return->getRetValue() ||
      !bufferVarConstant(Empty->getLHS(), BO_EQ, Count, 0) ||
      !bufferVarConstant(Empty->getRHS(), BO_EQ, Stride, 0))
    return false;
  const auto *Minimum = bufferGuard(Items[1]);
  if (!Minimum || Minimum->getOpcode() != BO_EQ || directVariable(Minimum->getLHS()) != Stride ||
      !bufferExtremum(Minimum->getRHS(), Width, /*Minimum=*/true, Ctx) || !raisesBufferError(Items[1]))
    return false;
  const auto *Magnitude = localConstant(Items[2]);
  const auto *Abs = Magnitude ? dyn_cast<ConditionalOperator>(Magnitude->getInit()->IgnoreImplicit()) : nullptr;
  const auto *Negate = Abs ? dyn_cast<UnaryOperator>(Abs->getTrueExpr()->IgnoreParenImpCasts()) : nullptr;
  if (!Abs || !Negate || Negate->getOpcode() != UO_Minus || directVariable(Negate->getSubExpr()) != Stride ||
      !bufferVarConstant(Abs->getCond(), BO_LT, Stride, 0) || directVariable(Abs->getFalseExpr()) != Stride)
    return false;
  const auto *Overflow = bufferGuard(Items[3]);
  const auto *Quotient = Overflow ? bufferComparison(Overflow->getRHS(), BO_Div) : nullptr;
  const auto *Update = dyn_cast<CompoundAssignOperator>(Items[4]);
  const auto *Cost = Update ? bufferComparison(Update->getRHS(), BO_Mul) : nullptr;
  return Overflow && Overflow->getOpcode() == BO_GT && directVariable(Overflow->getLHS()) == Count &&
         Quotient && directVariable(Quotient->getLHS()) == Remaining &&
         directVariable(Quotient->getRHS()) == Magnitude && raisesBufferError(Items[3]) &&
         Update && Update->getOpcode() == BO_SubAssign && directVariable(Update->getLHS()) == Remaining &&
         Cost && directVariable(Cost->getLHS()) == Count && directVariable(Cost->getRHS()) == Magnitude;
}

bool fillBufferCoordinates(const Stmt *Item, const VarDecl &Indices, const VarDecl &Shape, const VarDecl &Strides,
                           const VarDecl &Coordinates, const VarDecl &Forward, const VarDecl &Backward,
                           const ASTContext &Ctx) {
  const auto &SM = Ctx.getSourceManager();
  const auto *Loop = dyn_cast<ForStmt>(Item);
  const auto *Body = Loop ? dyn_cast<CompoundStmt>(Loop->getBody()) : nullptr;
  const auto *Axis = Loop && Loop->getInit() ? localVariable(Loop->getInit()) : nullptr;
  const auto *Test = Loop ? bufferComparison(Loop->getCond(), BO_LT) : nullptr;
  const auto *Step = Loop ? dyn_cast_or_null<UnaryOperator>(Loop->getInc()) : nullptr;
  if (!Body || Body->size() != 8 || !Axis || !Axis->getInit() || !isInteger(Axis->getInit(), 0) ||
      !Ctx.hasSameType(Axis->getType(), Ctx.getSizeType()) || !Test || directVariable(Test->getLHS()) != Axis ||
      !bufferContainerMember(Test->getRHS(), Indices, "size", SM) ||
      !Step || Step->getOpcode() != UO_PreInc || directVariable(Step->getSubExpr()) != Axis)
    return false;
  const auto Items = Body->body_begin();
  llvm::SmallVector<const Expr *, 3> Bounds;
  bufferDisjunction(simpleGuardCondition(dyn_cast<IfStmt>(Items[0])), Bounds);
  if (Bounds.size() != 3 || !raisesBufferError(Items[0]))
    return false;
  const VarDecl *const Arrays[] = {&Coordinates, &Shape, &Strides};
  for (unsigned I = 0; I < Bounds.size(); ++I) {
    const auto *Bound = bufferComparison(Bounds[I], BO_GE);
    if (!Bound || directVariable(Bound->getLHS()) != Axis ||
        !bufferContainerMember(Bound->getRHS(), *Arrays[I], "size", SM))
      return false;
  }
  const auto *Dimension = localConstant(Items[1]);
  const auto *Index = localConstant(Items[2]);
  if (!Dimension || !Index || !bufferIndex(Dimension->getInit(), Shape, *Axis, SM) ||
      !bufferIndex(Index->getInit(), Indices, *Axis, SM))
    return false;
  llvm::SmallVector<const Expr *, 2> Limits;
  bufferDisjunction(simpleGuardCondition(dyn_cast<IfStmt>(Items[3])), Limits);
  const auto *OutOfRange = Limits.size() == 2 ? bufferComparison(Limits[1], BO_GE) : nullptr;
  const auto *Limit = OutOfRange ? dyn_cast<CXXStaticCastExpr>(OutOfRange->getRHS()->IgnoreParenImpCasts()) : nullptr;
  if (!OutOfRange || !bufferVarConstant(Limits[0], BO_LE, Dimension, 0) ||
      directVariable(OutOfRange->getLHS()) != Index || !Limit ||
      !Ctx.hasSameType(Limit->getType(), Ctx.getSizeType()) || directVariable(Limit->getSubExpr()) != Dimension ||
      !raisesBufferError(Items[3]))
    return false;
  const auto *Coordinate = localConstant(Items[4]);
  const auto *Cast = Coordinate ? dyn_cast<CXXStaticCastExpr>(Coordinate->getInit()->IgnoreImplicit()) : nullptr;
  const auto *Stride = localConstant(Items[5]);
  const auto *Charge = directCall(Items[6]);
  const auto *BudgetCheck = Charge ? Charge->getDirectCallee() : nullptr;
  const auto *Budget = Charge && Charge->getNumArgs() == 3
                           ? dyn_cast<ConditionalOperator>(Charge->getArg(0)->IgnoreParenImpCasts()) : nullptr;
  const auto *Assign = dyn_cast<BinaryOperator>(Items[7]);
  const auto Width = Forward.getType();
  return Cast && Ctx.hasSameType(Cast->getType(), Width) && directVariable(Cast->getSubExpr()) == Index &&
         Stride && bufferIndex(Stride->getInit(), Strides, *Axis, SM) && Budget &&
         bufferVarConstant(Budget->getCond(), BO_LT, Stride, 0) &&
         directVariable(Budget->getTrueExpr()) == &Backward && directVariable(Budget->getFalseExpr()) == &Forward &&
         directVariable(Charge->getArg(1)) == Coordinate && directVariable(Charge->getArg(2)) == Stride &&
         BudgetCheck && bufferOffsetBudget(*BudgetCheck, Width) &&
         Assign && Assign->getOpcode() == BO_Assign && bufferIndex(Assign->getLHS(), Coordinates, *Axis, SM) &&
         directVariable(Assign->getRHS()) == Coordinate;
}

const CallExpr *proveStridedBufferElement(const CXXMethodDecl &Method, const BufferFields &Fields,
                                         llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Method.getBody());
  if (!Method.getIdentifier() || Method.getName() != "element" || Method.getNumParams() != 1 ||
      !Method.isConst() || Method.isVirtual() || !Body || Body->size() != 10 || !bindsBufferReceiver(Method))
    return nullptr;
  const auto &Ctx = Method.getASTContext();
  const auto &SM = Ctx.getSourceManager();
  const auto *Indices = Method.getParamDecl(0);
  const auto *IndexSpan = systemStdType(Indices->getType(), "span", SM);
  if (!IndexSpan || IndexSpan->getTemplateArgs().size() != 2 ||
      IndexSpan->getTemplateArgs()[0].getKind() != TemplateArgument::Type ||
      !Ctx.hasSameType(IndexSpan->getTemplateArgs()[0].getAsType(), Ctx.getSizeType().withConst()))
    return nullptr;
  const ClassTemplateSpecializationDecl *View = nullptr;
  QualType Element;
  if (!bufferSpanTypes(Method.getReturnType(), /*Writable=*/false, Ctx, View, Element))
    return nullptr;

  const auto Items = Body->body_begin();
  const auto *Shape = localConstant(Items[0]);
  const auto *Strides = localConstant(Items[1]);
  if (!Shape || !Strides || !bufferMetadataLocal(*Shape, Method, Fields, "dimensions") ||
      !bufferMetadataLocal(*Strides, Method, Fields, "strides") ||
      !bufferRankGuard(Items[2], *Fields.Buffer, *Indices, *Shape, *Strides, Ctx) ||
      !bufferDirectGuard(Items[3], *Fields.Buffer))
    return nullptr;
  const auto *Coordinates = localVariable(Items[4]);
  const auto *Array = Coordinates ? systemStdType(Coordinates->getType(), "array", SM) : nullptr;
  const auto *Init = Coordinates && Coordinates->getInit()
                         ? dyn_cast<InitListExpr>(Coordinates->getInit()->IgnoreImplicit()) : nullptr;
  const auto *Written = Init && Init->isSemanticForm() && Init->getSyntacticForm() ? Init->getSyntacticForm() : Init;
  const auto *Forward = localVariable(Items[5]);
  const auto *Backward = localVariable(Items[6]);
  if (!Array || !Written || Written->getNumInits() || !Forward || !Backward ||
      !Forward->getInit() || !Backward->getInit())
    return nullptr;
  const auto &Args = Array->getTemplateArgs();
  const auto Width = Forward->getType();
  const auto *High = bufferComparison(Forward->getInit(), BO_Sub);
  const auto *WidthMinusOne = High ? bufferComparison(High->getRHS(), BO_Sub) : nullptr;
  if (Args.size() != 2 || Args[0].getKind() != TemplateArgument::Type || Args[1].getKind() != TemplateArgument::Integral ||
      Args[1].getAsIntegral() != 64 || !Ctx.hasSameType(Args[0].getAsType(), Width) ||
      !Width->isSignedIntegerType() || !Ctx.hasSameType(Width, Backward->getType()) ||
      !High || !bufferExtremum(High->getLHS(), Width, /*Minimum=*/false, Ctx) ||
      !WidthMinusOne || !namesBufferField(WidthMinusOne->getLHS(), *Fields.Buffer, "itemsize") ||
      !isInteger(WidthMinusOne->getRHS(), 1) || !bufferExtremum(Backward->getInit(), Width, /*Minimum=*/false, Ctx) ||
      !fillBufferCoordinates(Items[7], *Indices, *Shape, *Strides, *Coordinates, *Forward, *Backward, Ctx))
    return nullptr;

  const auto *Address = localConstant(Items[8]);
  const auto *Lookup = Address ? directCall(Address->getInit()) : nullptr;
  if (!Lookup || Lookup->getNumArgs() != 2 || !fromCPython(*Lookup, Ctx, "pybuffer.h") ||
      Lookup->getDirectCallee()->getName() != "PyBuffer_GetPointer" ||
      !Ctx.hasSameType(Lookup->getType(), Ctx.getPointerType(Ctx.VoidTy)))
    return nullptr;
  const auto *Slot = addressExpression(Lookup->getArg(0));
  const auto *Data = bufferContainerMember(Lookup->getArg(1), *Coordinates, "data", SM);
  const auto *Result = bufferMetadataResult(Items[9]);
  if (!Slot || !namesStorage(Slot->getSubExpr(), *Fields.Buffer) || !Data ||
      !Result || Result->getNumArgs() != 2 ||
      Result->getConstructor()->getParent()->getCanonicalDecl() != View->getCanonicalDecl())
    return nullptr;
  const auto *Bytes = dyn_cast<CXXStaticCastExpr>(Result->getArg(0)->IgnoreParenImpCasts());
  const auto *Length = dyn_cast<CXXStaticCastExpr>(Result->getArg(1)->IgnoreParenImpCasts());
  if (!Bytes || !Ctx.hasSameType(Bytes->getType(), Ctx.getPointerType(Element)) ||
      directVariable(Bytes->getSubExpr()) != Address || !Length ||
      !Ctx.hasSameType(Length->getType(), Ctx.getSizeType()) ||
      !namesBufferField(Length->getSubExpr(), *Fields.Buffer, "itemsize"))
    return nullptr;

  // Every operand passed to CPython describes this export. The coordinate
  // array has one verified index per active dimension and lives through the
  // lookup. The result belongs to the export, not that array.
  Operations.insert(Slot);
  Operations.insert(Data);
  Operations.insert(Lookup);
  Operations.insert(Bytes);
  Operations.insert(Result);
  return Lookup;
}

bool proveBufferOrigin(const CXXMethodDecl &Method, const BufferFields &Fields,
                       llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Method.getBody());
  if (!Method.getIdentifier() || Method.getName() != "origin_bytes" || Method.getNumParams() ||
      !Method.isConst() || Method.isVirtual() || !Body || Body->size() != 3 || !bindsBufferReceiver(Method))
    return false;
  const auto &Ctx = Method.getASTContext();
  const ClassTemplateSpecializationDecl *View = nullptr;
  QualType Element;
  if (!bufferSpanTypes(Method.getReturnType(), /*Writable=*/false, Ctx, View, Element))
    return false;
  const auto Items = Body->body_begin();
  const auto *Empty = dyn_cast<IfStmt>(Items[0]);
  const auto *Zero = Empty ? simpleGuardCondition(Empty) : nullptr;
  llvm::SmallVector<const Expr *, 3> Invalid;
  bufferDisjunction(simpleGuardCondition(dyn_cast<IfStmt>(Items[1])), Invalid);
  if (!bufferFieldConstant(Zero, BO_EQ, *Fields.Buffer, "len", 0) || Invalid.size() != 3 ||
      !raisesBufferError(Items[1]) || !bufferFieldConstant(Invalid[0], BO_LE, *Fields.Buffer, "itemsize", 0))
    return false;
  const auto *Short = bufferComparison(Invalid[1], BO_LT);
  const auto *Null = bufferComparison(Invalid[2], BO_EQ);
  if (!Short || !namesBufferField(Short->getLHS(), *Fields.Buffer, "len") ||
      !namesBufferField(Short->getRHS(), *Fields.Buffer, "itemsize") ||
      !Null || !namesBufferField(Null->getLHS(), *Fields.Buffer, "buf") || !isNullLiteral(Null->getRHS()))
    return false;
  llvm::SmallPtrSet<const Expr *, 4> Verified;
  if (!proveBufferByteSpan(Empty->getThen(), *Fields.Buffer, *View, Element, "", Ctx, Verified) ||
      !proveBufferByteSpan(Items[2], *Fields.Buffer, *View, Element, "itemsize", Ctx, Verified))
    return false;
  Operations.insert(Verified.begin(), Verified.end());
  return true;
}

bool acquireMemoryviewInput(const CXXMethodDecl &Method, const BufferFields &Fields,
                            llvm::SmallPtrSetImpl<const Expr *> &Operations) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Method.getBody());
  const auto &Ctx = Method.getASTContext();
  if (!Body || Body->size() != 7 || !Method.getIdentifier() || Method.getName() != "acquire" ||
      Method.isStatic() || Method.isConst() || Method.isVirtual() || Method.getNumParams() != 1 ||
      !Ctx.hasSameType(Method.getReturnType(), Ctx.BoolTy))
    return false;
  const auto *Input = Method.getParamDecl(0);
  const auto Items = Body->body_begin();
  const auto *Taken = falseReturnCondition(Items[1]);
  const auto *Interpreter = localConstant(Items[2]);
  llvm::SmallPtrSet<const Expr *, 8> Verified;
  if (!isCPythonPointer(Input->getType(), Ctx.getSourceManager(), "_object") || !returnsFalseOnNull(Items[0], Input) ||
      !Taken || Taken->getOpcode() != BO_NE || !namesStorage(Taken->getLHS(), *Fields.Interpreter) ||
      !isNullLiteral(Taken->getRHS()) || !Interpreter ||
      !exactCurrentInterpreter(directCall(Interpreter->getInit()), Ctx, Verified) ||
      !proveExactBuiltinType(negatedOperand(returnsFalseOn(Items[3])), Input,
                             "PyMemoryView_Type", "memoryobject.h", Ctx, Verified))
    return false;

  const auto *Failed = falseReturnCondition(Items[4]);
  const auto *Acquire = Failed ? directCall(Failed->getLHS()) : nullptr;
  constexpr unsigned FullReadOnly = 0x11c; // PyBUF_INDIRECT | PyBUF_FORMAT.
  if (!Failed || Failed->getOpcode() != BO_NE || !isInteger(Failed->getRHS(), 0) ||
      !Acquire || Acquire->getNumArgs() != 3 || !fromCPython(*Acquire, Ctx, "pybuffer.h") ||
      Acquire->getDirectCallee()->getName() != "PyObject_GetBuffer" || directVariable(Acquire->getArg(0)) != Input ||
      !matchesBufferConstant(Acquire->getArg(2), FullReadOnly, Ctx))
    return false;
  const auto *Address = addressExpression(Acquire->getArg(1));
  const auto *Mark = dyn_cast<BinaryOperator>(Items[5]);
  const auto *Last = returnedValue(Items[6]);
  const auto *Success = Last ? dyn_cast<CXXBoolLiteralExpr>(Last->IgnoreParenImpCasts()) : nullptr;
  if (!Address || !namesStorage(Address->getSubExpr(), *Fields.Buffer) ||
      !Mark || Mark->getOpcode() != BO_Assign || !namesStorage(Mark->getLHS(), *Fields.Interpreter) ||
      directVariable(Mark->getRHS()) != Interpreter || !Success || !Success->getValue())
    return false;

  Operations.insert(Verified.begin(), Verified.end());
  Operations.insert(Address);
  Operations.insert(Acquire);
  return true;
}

bool borrowsBufferDescription(const CXXMethodDecl &Member, const BufferFields &Fields) {
  const auto &Ctx = Member.getASTContext();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Member.getBody());
  return Member.isConst() && !Member.isVirtual() && !Member.getNumParams() && bindsBufferReceiver(Member) &&
         Body && Body->size() == 1 &&
         Ctx.hasSameType(Member.getReturnType(), Ctx.getLValueReferenceType(Fields.Buffer->getType().withConst())) &&
         namesStorage(returnedValue(Body->body_front()), *Fields.Buffer);
}

bool checkMemoryviewOwner(const CXXRecordDecl &Record, const BufferFields &Fields) {
  bool Default = false, Acquire = false, Release = false, Borrow = false;
  for (const auto *Member : Record.getDefinition()->methods()) {
    if (Member->isDeleted() || Member->isImplicit())
      continue;
    if (Member->getAccess() != AS_public)
      return false;
    llvm::SmallPtrSet<const Expr *, 8> Verified;
    if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(Member); Ctor && !Default) {
      if (!Ctor->isDefaultConstructor() || !Ctor->isDefaulted())
        return false;
      Default = true;
    } else if (const auto *Dtor = dyn_cast<CXXDestructorDecl>(Member); Dtor && !Release) {
      if (!releaseBuffer(*Dtor, Fields, Verified))
        return false;
      Release = true;
    } else if (!Borrow && Member->getIdentifier() && Member->getName() == "view" &&
               Member->getRefQualifier() == RQ_LValue && borrowsBufferDescription(*Member, Fields)) {
      Borrow = true;
    } else if (!Acquire && acquireMemoryviewInput(*Member, Fields, Verified)) {
      Acquire = true;
    } else {
      return false;
    }
  }
  return Default && Acquire && Release && Borrow;
}

bool checkBufferOwner(const CXXRecordDecl &Record, const BufferFields &Fields) {
  const auto *Definition = Record.getDefinition();
  if (Definition->hasSimpleCopyConstructor() || Definition->hasSimpleMoveConstructor() ||
      Definition->hasSimpleCopyAssignment() || Definition->hasSimpleMoveAssignment())
    return false;
  if (!Fields.Flags)
    return checkMemoryviewOwner(Record, Fields);
  bool Acquire = false, Release = false, Borrow = false;
  for (const auto *Member : Definition->methods()) {
    if (Member->isDeleted() || Member->isImplicit())
      continue;
    llvm::SmallPtrSet<const Expr *, 8> Operations;
    if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(Member); Ctor && !Acquire) {
      if (!acquireBuffer(*Ctor, Fields, Operations))
        return false;
      Acquire = true;
    } else if (const auto *Dtor = dyn_cast<CXXDestructorDecl>(Member); Dtor && !Release) {
      if (!releaseBuffer(*Dtor, Fields, Operations))
        return false;
      Release = true;
    } else if (!Borrow && Member->getIdentifier() && Member->getName() == "view" &&
               Member->getNumParams() == 0 && Member->isConst() && !Member->isVirtual()) {
      if (!borrowsBufferDescription(*Member, Fields))
        return false;
      Borrow = true;
    } else if (!proveBufferMetadata(*Member, Fields, Operations) &&
               !proveContiguousBufferBytes(*Member, Fields, Operations) &&
               !proveBufferOrigin(*Member, Fields, Operations) &&
               !proveStridedBufferElement(*Member, Fields, Operations)) {
      return false;
    }
  }
  return Acquire && Release && Borrow;
}

} // namespace

bool hasProvenBufferExport(const CXXRecordDecl &Record) {
  const auto Fields = bufferFields(Record);
  return Fields && checkBufferOwner(Record, *Fields);
}

bool provesBufferElementBorrow(const FunctionDecl &Function, const CallExpr &Call) {
  const auto *Method = dyn_cast<CXXMethodDecl>(&Function);
  const auto *Callee = Call.getDirectCallee();
  if (!Method || !Callee || !Callee->getIdentifier() || Callee->getName() != "PyBuffer_GetPointer")
    return false;
  const auto Fields = bufferFields(*Method->getParent());
  llvm::SmallPtrSet<const Expr *, 8> Operations;
  return Fields && Fields->Flags && proveStridedBufferElement(*Method, *Fields, Operations) == &Call;
}

bool declaresBufferExport(const CXXRecordDecl &Record) {
  return hasMarker(Record, "safe_cxx.cpython.buffer_export") || declaresMemoryviewInput(Record);
}

bool isBufferExportStorage(const FieldDecl &Field) {
  const auto *Record = dyn_cast<CXXRecordDecl>(Field.getParent());
  const auto Fields = Record ? bufferFields(*Record, /*VerifyInitializer=*/false) : std::nullopt;
  return Fields && (Fields->Buffer == &Field || Fields->Interpreter == &Field);
}

const Expr *bufferExportInitialization(const FieldDecl &Field, const Expr &Init) {
  const auto *Record = dyn_cast<CXXRecordDecl>(Field.getParent());
  const auto Fields = Record ? bufferFields(*Record, /*VerifyInitializer=*/false) : std::nullopt;
  if (!Fields || Fields->Buffer != &Field)
    return nullptr;
  const auto *List = dyn_cast<InitListExpr>(Init.IgnoreImplicit());
  const auto *Written = List && List->isSemanticForm() && List->getSyntacticForm()
                            ? List->getSyntacticForm() : List;
  if (!Written || Written->getNumInits())
    return nullptr;
  return List->isSemanticForm() ? List : List->getSemanticForm();
}

namespace {

// A generated overload transfers a strong claim only if each return is null
// or forwards a proved claim. Reject stored raw results and unknown or virtual
// producers. Statements that create, consume or borrow a reference remain
// subject to their own checks; this summary only describes the returned claim.
class ForwardedClaim {
  const ASTContext &Ctx;
  llvm::SmallPtrSet<const FunctionDecl *, 8> Active;
  llvm::DenseMap<const FunctionDecl *, bool> Verified;

  class Returns : public RecursiveASTVisitor<Returns> {
    ForwardedClaim &Claim;
    bool Found = false;

  public:
    explicit Returns(ForwardedClaim &Claim) : Claim(Claim) {}

    bool TraverseLambdaExpr(LambdaExpr *) { return true; }
    bool TraverseDecl(Decl *) { return true; }

    bool TraverseIfStmt(IfStmt *Branch) {
      if (Branch->isConstexpr())
        if (auto Taken = Branch->getNondiscardedCase(Claim.Ctx))
          return !*Taken || TraverseStmt(*Taken);
      return RecursiveASTVisitor::TraverseIfStmt(Branch);
    }

    bool VisitReturnStmt(ReturnStmt *Return) {
      Found = true;
      return Claim.proves(Return->getRetValue());
    }

    bool verify(Stmt *Body) { return TraverseStmt(Body) && Found; }
  };

public:
  explicit ForwardedClaim(const ASTContext &Ctx) : Ctx(Ctx) {}

  bool proves(const Expr *Value) {
    if (!Value)
      return false;
    if (isNullLiteral(Value))
      return true;
    if (const auto *Choose = dyn_cast<ConditionalOperator>(Value->IgnoreParenImpCasts()))
      return proves(Choose->getTrueExpr()) && proves(Choose->getFalseExpr());
    const auto *Call = directCall(Value);
    if (!Call || !isCPythonPointer(Call->getType(), Ctx.getSourceManager(), "_object"))
      return false;
    if (hasIndependentClaimResult(*Call))
      return true;
    const auto *Target = Call->getDirectCallee();
    const auto *Method = dyn_cast_or_null<CXXMethodDecl>(Target);
    if (!Target || (Method && Method->isVirtual()) || Target->isInvalidDecl() || Target->isVariadic())
      return false;
    const auto *Identity = Target->getCanonicalDecl();
    if (auto It = Verified.find(Identity); It != Verified.end())
      return It->second;
    Stmt *Body = Target->getBody();
    if (!Body || !Active.insert(Identity).second)
      return false;
    const bool Owned = Returns(*this).verify(Body);
    Active.erase(Identity);
    Verified.try_emplace(Identity, Owned);
    return Owned;
  }
};

// Revisit the same constructions at the end of the translation unit, when
// the concrete result-converter bodies are available. The ordinary checks
// still inspect the producer call, guard, return, and owner lifetime.
struct DispatchClaim {
  const CXXConstructExpr *Construction;
  const CallExpr *Producer;
};

static std::optional<DispatchClaim>
dispatchClaim(const IfStmt &Branch, const CXXRecordDecl &Owner, const ASTContext &Ctx) {
  if (!Branch.getInit() || Branch.getElse() || Branch.getConditionVariable())
    return std::nullopt;
  const auto *Local = localVariable(Branch.getInit());
  const auto *Pointer = ownerField(Owner);
  const auto *LocalOwner = Local ? Local->getType()->getAsCXXRecordDecl() : nullptr;
  if (!LocalOwner || !Pointer || Local->getType().hasQualifiers() ||
      LocalOwner->getCanonicalDecl() != Owner.getCanonicalDecl())
    return std::nullopt;

  const auto *Construction = exportClaimConstruction(Local, &Owner, Pointer->getType());
  const auto *Producer = Construction ? directCall(Construction->getArg(0)) : nullptr;
  if (!Producer || !Ctx.hasSameType(Producer->getType(), Pointer->getType()))
    return std::nullopt;

  const auto *Either = fastcallComparison(Branch.getCond(), BO_LOr);
  const auto *Present = Either ? fastcallComparison(Either->getLHS(), BO_NE) : nullptr;
  const auto *Pending = Either ? directCall(Either->getRHS()) : nullptr;
  const auto *Error = Pending ? Pending->getDirectCallee() : nullptr;
  if (!Present || !isNullLiteral(Present->getRHS()) ||
      !readOwnedReference(Present->getLHS(), Local, &Owner, Pointer->getType()) ||
      !Error || Pending->getNumArgs() || adapterKind(*Error) != AdapterKind::ErrorIndicator ||
      !hasProvenCPythonAdapter(*Error))
    return std::nullopt;

  const auto *Body = dyn_cast<CompoundStmt>(Branch.getThen());
  const Expr *Result = Body && Body->size() == 1 ? returnedValue(Body->body_front()) : nullptr;
  if (!Result)
    return std::nullopt;
  const auto *Move = dyn_cast<CXXConstructExpr>(Result->IgnoreImplicit());
  if (Move) {
    if (Move->getNumArgs() != 1 ||
        Move->getConstructor()->getParent()->getCanonicalDecl() != Owner.getCanonicalDecl() ||
        ownerMethod(*Move->getConstructor(), Pointer->getType()) != OwnerMethod::Move)
      return std::nullopt;
    Result = Move->getArg(0);
  }
  if (directVariable(Result) != Local)
    return std::nullopt;
  return DispatchClaim{Construction, Producer};
}

static llvm::SmallVector<DispatchClaim, 2> dispatchClaims(const FunctionDecl &Function) {
  llvm::SmallVector<DispatchClaim, 2> Claims;
  if (!declaresFastcallDispatch(Function) || !Function.doesThisDeclarationHaveABody())
    return Claims;

  const auto *Owner = Function.getReturnType()->getAsCXXRecordDecl();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  const auto *Try = Body && Body->size() == 1 ? dyn_cast<CXXTryStmt>(Body->body_front()) : nullptr;
  if (!Owner || !isProvenOwner(*Owner) || !Try)
    return Claims;

  for (const Stmt *Item : Try->getTryBlock()->body())
    if (const auto *Branch = dyn_cast<IfStmt>(Item))
      if (auto Claim = dispatchClaim(*Branch, *Owner, Function.getASTContext()))
        Claims.push_back(*Claim);
  return Claims;
}

bool verifyDispatchClaims(const FunctionDecl &Function) {
  ForwardedClaim Proven(Function.getASTContext());
  for (const auto &Claim : dispatchClaims(Function))
    if (!Proven.proves(Claim.Producer))
      return false;
  return true;
}

static std::optional<DispatchClaim> ownedListConversion(const FunctionDecl &Function) {
  const auto *Template = Function.getPrimaryTemplate();
  if (!Template || !declaresOwnedListConversion(*Template) ||
      Function.getTemplateSpecializationKind() != TSK_ImplicitInstantiation ||
      Function.getNumParams() != 2 || !Function.doesThisDeclarationHaveABody())
    return std::nullopt;
  const auto &Ctx = Function.getASTContext();
  const auto *Value = Function.getParamDecl(0);
  const auto *Module = Function.getParamDecl(1);
  const auto *Input = Value->getType()->getAs<LValueReferenceType>();
  const auto *Owner = Function.getReturnType()->getAsCXXRecordDecl();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  if (!Input || !Input->getPointeeType().isConstQualified() || !Owner ||
      !isProvenOwner(*Owner) || !Body || Body->size() != 1 ||
      !isCPythonPointer(Module->getType(), Ctx.getSourceManager(), "_object"))
    return std::nullopt;

  const auto *Construction = returnedClaimConstruction(Body->body_front());
  const auto *Producer = Construction && Construction->getNumArgs() == 1
                             ? directCall(Construction->getArg(0)) : nullptr;
  if (!Producer || Producer->getNumArgs() != 2 ||
      !Ctx.hasSameType(Producer->getType(), Module->getType()) ||
      Construction->getConstructor()->getParent()->getCanonicalDecl() != Owner->getCanonicalDecl() ||
      ownerMethod(*Construction->getConstructor(), Producer->getType()) != OwnerMethod::Adopt ||
      directVariable(Producer->getArg(0)) != Value || directVariable(Producer->getArg(1)) != Module)
    return std::nullopt;
  return DispatchClaim{Construction, Producer};
}

bool verifyOwnedListConversion(const FunctionDecl &Function) {
  const auto Claim = ownedListConversion(Function);
  return Claim && ForwardedClaim(Function.getASTContext()).proves(Claim->Producer);
}

static const MemberExpr *recordFieldUse(const Expr *Input, const FieldDecl *Field,
                                        const VarDecl *Record) {
  const auto *Member = Input ? dyn_cast<MemberExpr>(Input->IgnoreParenImpCasts()) : nullptr;
  return Member && Member->isArrow() && Member->getMemberDecl() == Field &&
                 directVariable(Member->getBase()) == Record ? Member : nullptr;
}

bool usesExactRecordRegion(const FunctionDecl &Accessor) {
  const auto &Ctx = Accessor.getASTContext();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Accessor.getBody());
  if (!Body || (Body->size() != 2 && Body->size() != 3) || Accessor.getNumParams() != 1)
    return false;
  const auto *Object = Accessor.getParamDecl(0);
  const auto *Alias = dyn_cast<DeclStmt>(Body->body_front());
  if (!Alias || !Alias->isSingleDecl() || !isa<TypeAliasDecl>(Alias->getSingleDecl()) ||
      !Object->hasAttr<LifetimeBoundAttr>() ||
      !isCPythonPointer(Object->getType(), Ctx.getSourceManager(), "_object"))
    return false;
  if (Body->size() == 3) {
    const auto *Collecting = dyn_cast<IfStmt>(Body->body_begin()[1]);
    if (!Collecting || !Collecting->isConstexpr() || Collecting->getElse() ||
        Collecting->getInit() || Collecting->getConditionVariable())
      return false;
    const auto Taken = Collecting->getNondiscardedCase(Ctx);
    if (!Taken || *Taken)
      return false;
  }
  const auto *Result = returnedValue(Body->body_back());
  const auto *Cast = Result ? dyn_cast<CXXStaticCastExpr>(Result->IgnoreParenImpCasts()) : nullptr;
  const auto *Region = Cast ? directCall(Cast->getSubExpr()) : nullptr;
  if (!Region || Region->getNumArgs() != 2 || !Region->getType()->isVoidPointerType() ||
      !fromCPython(*Region, Ctx, "object.h") ||
      Region->getDirectCallee()->getName() != "PyObject_GetTypeData" ||
      directVariable(Region->getArg(0)) != Object)
    return false;
  const auto *Type = directCall(Region->getArg(1));
  return Type && Type->getNumArgs() == 1 && fromCPython(*Type, Ctx, "object.h") &&
         Type->getDirectCallee()->getName() == "Py_TYPE" &&
         isCPythonPointer(Type->getType(), Ctx.getSourceManager(), "_typeobject") &&
         directVariable(Type->getArg(0)) == Object;
}

static bool isStandardRecordPlacement(const CXXNewExpr &Placement, const ASTContext &Ctx) {
  const auto *Allocate = Placement.getOperatorNew();
  return Placement.isGlobalNew() && !Placement.isArray() && Placement.getNumPlacementArgs() == 1 &&
         Allocate && Allocate->getNumParams() == 2 && !Allocate->isVariadic() &&
         // VCRuntime declares the global placement operator in extern "C++".
         Allocate->getDeclContext()->getRedeclContext()->isTranslationUnit() &&
         Allocate->getOverloadedOperator() == OO_New &&
         Allocate->getReturnType()->isVoidPointerType() &&
         Ctx.hasSameType(Allocate->getParamDecl(0)->getType(), Ctx.getSizeType()) &&
         Allocate->getParamDecl(1)->getType()->isVoidPointerType() &&
         llvm::all_of(Allocate->redecls(), [&](const FunctionDecl *Decl) {
           return Ctx.getSourceManager().isInSystemHeader(Decl->getLocation());
         });
}

static bool recordLayoutFor(const CXXRecordDecl *Record, QualType Native,
                            const ASTContext &Ctx) {
  const auto *Definition = Record ? Record->getDefinition() : nullptr;
  const auto *Specialization = dyn_cast_or_null<ClassTemplateSpecializationDecl>(Definition);
  if (!Specialization || !Specialization->isStandardLayout())
    return false;
  const auto &Types = Specialization->getTemplateArgs();
  return Types.size() && Types[0].getKind() == TemplateArgument::Type &&
         Ctx.hasSameType(Types[0].getAsType(), Native);
}

static const FieldDecl *inlinePayloadBytes(QualType Record, const FieldDecl &Storage,
                                           QualType Native, const ASTContext &Ctx) {
  const auto *RecordType = Record->getAsCXXRecordDecl();
  const auto *Layout = Storage.getType()->getAsCXXRecordDecl();
  if (!RecordType || !recordLayoutFor(Layout, Native, Ctx) ||
      std::distance(Layout->field_begin(), Layout->field_end()) != 1)
    return nullptr;
  const auto *Bytes = *Layout->field_begin();
  const auto *Array = Ctx.getAsConstantArrayType(Bytes->getType());
  const auto *Byte = Array ? Array->getElementType()->getAs<EnumType>() : nullptr;
  return Byte && Byte->getDecl()->getIdentifier() && Byte->getDecl()->getName() == "byte" &&
                 Byte->getDecl()->isInStdNamespace() &&
                 Ctx.getSourceManager().isInSystemHeader(Byte->getDecl()->getLocation()) &&
                 Ctx.getTypeSizeInChars(Bytes->getType()) == Ctx.getTypeSizeInChars(Native) &&
                 Ctx.getTypeAlignInChars(Storage.getType()) >= Ctx.getTypeAlignInChars(Native) &&
                 Ctx.getTypeAlignInChars(Record) >= Ctx.getTypeAlignInChars(Native) &&
                 Ctx.getASTRecordLayout(Layout).getFieldOffset(Bytes->getFieldIndex()) == 0 &&
                 Ctx.getASTRecordLayout(RecordType).getFieldOffset(Storage.getFieldIndex()) %
                         Ctx.getTypeAlign(Native) == 0 ? Bytes : nullptr;
}

// This models the in-place construction using an already-checked typed record
// borrow. The SDK void-pointer conversion still needs its own layout proof.
static const CXXNewExpr *proveInlineRecordPlacement(const FunctionDecl &Function) {
  const auto *Primary = Function.getPrimaryTemplate();
  const auto *TemplateArgs = Function.getTemplateSpecializationArgs();
  const auto *Owner = Function.getReturnType()->getAsCXXRecordDecl();
  const auto *FunctionBody = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  if (!Primary || !Primary->getIdentifier() || Primary->getName() != "construct_record" ||
      Function.getTemplateSpecializationKind() != TSK_ImplicitInstantiation ||
      !TemplateArgs || !TemplateArgs->size() || (*TemplateArgs)[0].getKind() != TemplateArgument::Type ||
      !Owner || !isProvenOwner(*Owner) || !FunctionBody || FunctionBody->size() != 2 ||
      Function.getNumParams() < 2)
    return nullptr;
  const auto &Ctx = Function.getASTContext();
  const auto Native = (*TemplateArgs)[0].getAsType();
  if (!Native->isObjectType() || Native->isIncompleteType() || Native->isDependentType())
    return nullptr;
  const auto *Branch = dyn_cast<IfStmt>(FunctionBody->body_back());
  if (!Branch || !Branch->isConstexpr() || Branch->getInit() || Branch->getConditionVariable())
    return nullptr;
  const auto Active = Branch->getNondiscardedCase(Ctx);
  const auto *Body = Active && *Active == Branch->getThen() ? dyn_cast<CompoundStmt>(*Active) : nullptr;
  if (!Body || Body->size() != 9)
    return nullptr;
  const auto *Items = Body->body_begin();
  for (const Stmt *Assertion : ArrayRef<const Stmt *>(Items, 2)) {
    const auto *Declaration = dyn_cast<DeclStmt>(Assertion);
    if (!Declaration || !Declaration->isSingleDecl() || !isa<StaticAssertDecl>(Declaration->getSingleDecl()))
      return nullptr;
  }
  const auto *Pointer = ownerField(*Owner);
  const auto *Object = localVariable(Items[2]);
  if (!Pointer)
    return nullptr;
  const auto *Init = exportClaimConstruction(Object, Owner, Pointer->getType());
  const auto *Allocation = Init ? directCall(Init->getArg(0)) : nullptr;
  const auto *Allocate = Allocation ? Allocation->getDirectCallee() : nullptr;
  const auto *Null = dyn_cast<IfStmt>(Items[3]);
  const auto *IsNull = Null ? dyn_cast<UnaryOperator>(Null->getCond()->IgnoreParenImpCasts()) : nullptr;
  const auto *Empty = Null ? returnedClaimConstruction(Null->getThen()) : nullptr;
  if (!Allocate || adapterKind(*Allocate) != AdapterKind::Allocate || !hasProvenCPythonAdapter(*Allocate) ||
      Allocation->getNumArgs() != 1 || directVariable(Allocation->getArg(0)) != Function.getParamDecl(0) ||
      !Null || Null->getElse() || Null->getInit() || Null->getConditionVariable() ||
      !IsNull || IsNull->getOpcode() != UO_LNot ||
      !readOwnedReference(IsNull->getSubExpr(), Object, Owner, Pointer->getType()) ||
      !Empty || Empty->getNumArgs() != 1 || !isNullLiteral(Empty->getArg(0)) ||
      Empty->getConstructor()->getParent()->getCanonicalDecl() != Owner->getCanonicalDecl())
    return nullptr;
  const auto *Record = localVariable(Items[4]);
  const auto *Region = Record ? directCall(Record->getInit()) : nullptr;
  const auto *Accessor = Region ? Region->getDirectCallee() : nullptr;
  const auto *RecordType = Region && Region->getType()->isPointerType()
                               ? Region->getType()->getPointeeType()->getAsCXXRecordDecl() : nullptr;
  if (!Accessor || Region->getNumArgs() != 1 || !recordLayoutFor(RecordType, Native, Ctx) ||
      !usesExactRecordRegion(*Accessor) ||
      !readOwnedReference(Region->getArg(0), Object, Owner, Pointer->getType()))
    return nullptr;
  auto Fields = RecordType->field_begin();
  if (std::distance(Fields, RecordType->field_end()) != 2)
    return nullptr;
  const auto *Storage = *Fields++;
  const auto *Live = *Fields;
  const auto *Bytes = inlinePayloadBytes(Region->getType()->getPointeeType(), *Storage, Native, Ctx);
  if (!Bytes || !Live->getType()->isBooleanType())
    return nullptr;
  const auto *Busy = dyn_cast<IfStmt>(Items[5]);
  const auto *Failure = Busy ? dyn_cast<Expr>(Busy->getThen()) : nullptr;
  if (!Busy || Busy->getElse() || Busy->getInit() || Busy->getConditionVariable() ||
      !recordFieldUse(Busy->getCond(), Live, Record) || !Failure ||
      !isa<CXXThrowExpr>(Failure->IgnoreImplicit()))
    return nullptr;
  const auto *PlacementExpr = dyn_cast<Expr>(Items[6]);
  const auto *Placement = PlacementExpr ? dyn_cast<CXXNewExpr>(PlacementExpr->IgnoreImplicit()) : nullptr;
  if (!Placement || !isStandardRecordPlacement(*Placement, Ctx) ||
      !Ctx.hasSameType(Placement->getAllocatedType(), Native))
    return nullptr;
  const auto *Destination = dyn_cast<MemberExpr>(Placement->getPlacementArg(0)->IgnoreParenImpCasts());
  if (!Destination || Destination->isArrow() || Destination->getMemberDecl() != Bytes ||
      !recordFieldUse(Destination->getBase(), Storage, Record))
    return nullptr;
  const auto *Factory = directCall(Placement->getInitializer());
  const auto *Invoke = dyn_cast_or_null<CXXOperatorCallExpr>(Factory);
  if (!Invoke || Invoke->getOperator() != OO_Call || !Ctx.hasSameType(Invoke->getType(), Native) ||
      !Invoke->isPRValue() || Invoke->getNumArgs() + 1 != Function.getNumParams() ||
      directVariable(Invoke->getArg(0)) != Function.getParamDecl(1))
    return nullptr;
  for (unsigned I = 1; I < Invoke->getNumArgs(); ++I)
    if (directVariable(Invoke->getArg(I)) != Function.getParamDecl(I + 1))
      return nullptr;
  const auto *Mark = dyn_cast<BinaryOperator>(Items[7]);
  const auto *State = Mark ? dyn_cast<MemberExpr>(Mark->getLHS()->IgnoreParenImpCasts()) : nullptr;
  const auto *Ready = Mark ? dyn_cast<CXXBoolLiteralExpr>(Mark->getRHS()->IgnoreParenImpCasts()) : nullptr;
  const auto *Data = State ? directCall(State->getBase()) : nullptr;
  const auto *DataFn = Data ? Data->getDirectCallee() : nullptr;
  if (!Mark || Mark->getOpcode() != BO_Assign || !State || !State->isArrow() ||
      State->getMemberDecl() != Live || !Ready || !Ready->getValue() ||
      !DataFn || DataFn->getCanonicalDecl() != Accessor->getCanonicalDecl() ||
      Data->getNumArgs() != 1 || !readOwnedReference(Data->getArg(0), Object, Owner, Pointer->getType()))
    return nullptr;
  const auto *Result = returnedValue(Items[8]);
  const auto *Return = Result ? dyn_cast<CXXConstructExpr>(Result->IgnoreImplicit()) : nullptr;
  return Return && Return->getNumArgs() == 1 && directVariable(Return->getArg(0)) == Object &&
                 Return->getConstructor()->getParent()->getCanonicalDecl() == Owner->getCanonicalDecl() &&
                 ownerMethod(*Return->getConstructor(), Pointer->getType()) == OwnerMethod::Move
             ? Placement : nullptr;
}

static bool usesInlineLivePointer(const FunctionDecl &Function, QualType Native,
                                  const CXXRecordDecl &RecordType, const FieldDecl *Storage,
                                  const FieldDecl *Live) {
  const auto &Ctx = Function.getASTContext();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  if (!Body || Body->size() != 1 || Function.getNumParams() != 1 ||
      !Function.getReturnType()->isPointerType() ||
      !Ctx.hasSameType(Function.getReturnType()->getPointeeType(), Native))
    return false;
  const auto *Record = Function.getParamDecl(0);
  const auto Pointee = Record->getType()->isPointerType() ? Record->getType()->getPointeeType() : QualType();
  const auto *RecordDecl = Pointee.isNull() ? nullptr : Pointee->getAsCXXRecordDecl();
  if (!Record->hasAttr<LifetimeBoundAttr>() || !RecordDecl ||
      RecordDecl->getCanonicalDecl() != RecordType.getCanonicalDecl())
    return false;
  const auto *Branch = dyn_cast<IfStmt>(Body->body_front());
  if (!Branch || !Branch->isConstexpr() || Branch->getInit() || Branch->getConditionVariable())
    return false;
  const auto Active = Branch->getNondiscardedCase(Ctx);
  const auto *Read = Active && *Active == Branch->getThen() ? dyn_cast<CompoundStmt>(*Active) : nullptr;
  if (!Read || Read->size() != 2)
    return false;
  const auto *Guard = dyn_cast<IfStmt>(Read->body_front());
  const auto *Missing = Guard ? dyn_cast<UnaryOperator>(Guard->getCond()->IgnoreParenImpCasts()) : nullptr;
  if (!Missing || Missing->getOpcode() != UO_LNot || Guard->getElse() || Guard->getInit() ||
      Guard->getConditionVariable() || !recordFieldUse(Missing->getSubExpr(), Live, Record) ||
      !isNullLiteral(returnedValue(Guard->getThen())))
    return false;
  const auto *Launder = directCall(returnedValue(Read->body_back()));
  const auto *Library = Launder ? Launder->getDirectCallee() : nullptr;
  if (!Library || !Library->getIdentifier() || Library->getName() != "launder" ||
      !Library->isInStdNamespace() || Launder->getNumArgs() != 1 ||
      !Ctx.getSourceManager().isInSystemHeader(Library->getLocation()) ||
      !Ctx.hasSameType(Launder->getType(), Function.getReturnType()))
    return false;
  const auto *Address = dyn_cast<CXXReinterpretCastExpr>(Launder->getArg(0)->IgnoreParenImpCasts());
  const auto *Bytes = Address ? dyn_cast<MemberExpr>(Address->getSubExpr()->IgnoreParenImpCasts()) : nullptr;
  return Bytes && !Bytes->isArrow() &&
         Bytes->getMemberDecl() == inlinePayloadBytes(Pointee, *Storage, Native, Ctx) &&
         Ctx.hasSameType(Address->getType(), Function.getReturnType()) &&
         recordFieldUse(Bytes->getBase(), Storage, Record);
}

static bool isRecordDeallocationPrelude(const Stmt *Item, const ParmVarDecl *Object,
                                        StringRef Name, const ASTContext &Ctx) {
  const auto *Condition = dyn_cast<IfStmt>(Item);
  if (!Condition || !Condition->isConstexpr() || Condition->getInit() ||
      Condition->getConditionVariable() || Condition->getElse())
    return false;
  const auto Active = Condition->getNondiscardedCase(Ctx);
  if (!Active || !*Active)
    return Active.has_value();
  const Stmt *Operation = *Active;
  if (const auto *Compound = dyn_cast<CompoundStmt>(Operation))
    Operation = Compound->size() == 1 ? Compound->body_front() : nullptr;
  const auto *Call = directCall(Operation);
  return Call && Call->getNumArgs() == 1 && fromCPython(*Call, Ctx, "") &&
         Call->getDirectCallee()->getName() == Name && directVariable(Call->getArg(0)) == Object;
}

static const CXXMemberCallExpr *proveInlineRecordDestruction(const FunctionDecl &Function) {
  const auto *Arguments = Function.getTemplateSpecializationArgs();
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  if (!Arguments || !Arguments->size() || (*Arguments)[0].getKind() != TemplateArgument::Type ||
      !Body || Body->size() != 7 || Function.getNumParams() != 1 ||
      Function.getTemplateSpecializationKind() != TSK_ImplicitInstantiation)
    return nullptr;
  const auto &Ctx = Function.getASTContext();
  const auto Native = (*Arguments)[0].getAsType();
  const auto *NativeType = Native->getAsCXXRecordDecl();
  const auto *Object = Function.getParamDecl(0);
  const auto *Items = Body->body_begin();
  if (!NativeType || Native->isIncompleteType() ||
      !isRecordDeallocationPrelude(Items[0], Object, "PyObject_GC_UnTrack", Ctx) ||
      !isRecordDeallocationPrelude(Items[1], Object, "PyObject_ClearWeakRefs", Ctx))
    return nullptr;
  const auto *Record = localVariable(Items[2]);
  const auto *Region = Record ? directCall(Record->getInit()) : nullptr;
  const auto *Accessor = Region ? Region->getDirectCallee() : nullptr;
  const auto *RecordType = Region && Region->getType()->isPointerType()
                               ? Region->getType()->getPointeeType()->getAsCXXRecordDecl() : nullptr;
  if (!Accessor || Region->getNumArgs() != 1 || directVariable(Region->getArg(0)) != Object ||
      !recordLayoutFor(RecordType, Native, Ctx) || !usesExactRecordRegion(*Accessor) ||
      std::distance(RecordType->field_begin(), RecordType->field_end()) != 2)
    return nullptr;
  auto Fields = RecordType->field_begin();
  const auto *Storage = *Fields++;
  const auto *Live = *Fields;
  const auto *Branch = dyn_cast<IfStmt>(Items[3]);
  if (!Live->getType()->isBooleanType() || !Branch || !Branch->isConstexpr() ||
      Branch->getInit() || Branch->getConditionVariable())
    return nullptr;
  const auto Active = Branch->getNondiscardedCase(Ctx);
  const auto *Inline = Active && *Active == Branch->getThen() ? dyn_cast<CompoundStmt>(*Active) : nullptr;
  const auto *Present = Inline && Inline->size() == 1 ? dyn_cast<IfStmt>(Inline->body_front()) : nullptr;
  const auto *NativeObject = Present ? Present->getConditionVariable() : nullptr;
  const auto *Borrow = NativeObject ? directCall(NativeObject->getInit()) : nullptr;
  const auto *Read = Borrow ? Borrow->getDirectCallee() : nullptr;
  if (!Present || Present->getElse() || Present->getInit() || !NativeObject ||
      directVariable(Present->getCond()) != NativeObject || !Read ||
      Borrow->getNumArgs() != 1 || directVariable(Borrow->getArg(0)) != Record ||
      !usesInlineLivePointer(*Read, Native, *RecordType, Storage, Live))
    return nullptr;
  const auto *Retire = dyn_cast<CompoundStmt>(Present->getThen());
  if (!Retire || Retire->size() != 2)
    return nullptr;
  const auto *Clear = dyn_cast<BinaryOperator>(Retire->body_front());
  const auto *False = Clear ? dyn_cast<CXXBoolLiteralExpr>(Clear->getRHS()->IgnoreParenImpCasts()) : nullptr;
  const auto *Destroy = dyn_cast_or_null<CXXMemberCallExpr>(directCall(Retire->body_back()));
  const auto *Destructor = Destroy ? dyn_cast_or_null<CXXDestructorDecl>(Destroy->getMethodDecl()) : nullptr;
  return Clear && Clear->getOpcode() == BO_Assign && recordFieldUse(Clear->getLHS(), Live, Record) &&
                 False && !False->getValue() && Destructor && Destroy->getNumArgs() == 0 &&
                 Destructor->getParent()->getCanonicalDecl() == NativeType->getCanonicalDecl() &&
                 directVariable(Destroy->getImplicitObjectArgument()) == NativeObject
             ? Destroy : nullptr;
}

struct InlineRecordBorrow {
  const CXXRecordDecl *Layout;
  const CallExpr *Launder;
  const CXXReinterpretCastExpr *Address;
};

static bool recordTemplate(const FunctionDecl &Function, StringRef Name) {
  const auto *Primary = Function.getPrimaryTemplate();
  return Primary && Primary->getIdentifier() && Primary->getName() == Name &&
         Function.getTemplateSpecializationKind() == TSK_ImplicitInstantiation;
}

static const CXXRecordDecl *recordPointee(QualType Pointer) {
  if (Pointer.isNull() || !Pointer->isPointerType())
    return nullptr;
  const auto *Layout = Pointer->getPointeeType()->getAsCXXRecordDecl();
  return Layout ? Layout->getCanonicalDecl() : nullptr;
}

static std::optional<InlineRecordBorrow> inlineRecordBorrow(const FunctionDecl &Function) {
  const auto *Args = Function.getTemplateSpecializationArgs();
  if (!recordTemplate(Function, "record_native") || Function.isExternallyVisible() ||
      !Args || !Args->size() || (*Args)[0].getKind() != TemplateArgument::Type ||
      Function.getNumParams() != 1)
    return std::nullopt;
  const auto Native = (*Args)[0].getAsType();
  const auto *Layout = recordPointee(Function.getParamDecl(0)->getType());
  const auto &Ctx = Function.getASTContext();
  if (Native->isIncompleteType() || !recordLayoutFor(Layout, Native, Ctx))
    return std::nullopt;
  const auto *Definition = Layout->getDefinition();
  if (std::distance(Definition->field_begin(), Definition->field_end()) != 2)
    return std::nullopt;
  auto Field = Definition->field_begin();
  const auto *Storage = *Field++;
  const auto *Live = *Field;
  if (!Live->getType()->isBooleanType() ||
      !usesInlineLivePointer(Function, Native, *Definition, Storage, Live))
    return std::nullopt;
  const auto *Body = cast<CompoundStmt>(Function.getBody());
  const auto *Branch = cast<IfStmt>(Body->body_front());
  const auto *Active = cast<CompoundStmt>(Branch->getThen());
  const auto *Launder = directCall(returnedValue(Active->body_back()));
  const auto *Address = cast<CXXReinterpretCastExpr>(Launder->getArg(0)->IgnoreParenImpCasts());
  return InlineRecordBorrow{Layout, Launder, Address};
}

static bool isRecordValueBorrow(const FunctionDecl &Function) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
  if (!recordTemplate(Function, "record_value") || Function.isExternallyVisible() ||
      !Body || Body->size() != 1 || Function.getNumParams() != 1 ||
      !Function.getParamDecl(0)->hasAttr<LifetimeBoundAttr>() ||
      !Function.getReturnType()->isLValueReferenceType())
    return false;
  const auto *Branch = dyn_cast<IfStmt>(Body->body_front());
  if (!Branch || !Branch->isConstexpr() || Branch->getInit() || Branch->getConditionVariable())
    return false;
  const auto &Ctx = Function.getASTContext();
  const auto Active = Branch->getNondiscardedCase(Ctx);
  const auto *Read = Active && *Active == Branch->getElse() ? dyn_cast<CompoundStmt>(*Active) : nullptr;
  if (!Read || Read->size() != 3)
    return false;
  const auto Items = Read->body_begin();
  const auto *Native = localVariable(Items[0]);
  const auto *Borrow = Native ? directCall(Native->getInit()) : nullptr;
  const auto *Reader = Borrow ? Borrow->getDirectCallee() : nullptr;
  const auto *Region = Reader && Borrow->getNumArgs() == 1 ? directCall(Borrow->getArg(0)) : nullptr;
  const auto *Accessor = Region ? Region->getDirectCallee() : nullptr;
  const auto *Guard = dyn_cast<IfStmt>(Items[1]);
  const auto *Missing = Guard ? dyn_cast<UnaryOperator>(Guard->getCond()->IgnoreParenImpCasts()) : nullptr;
  const auto *Failure = Guard ? dyn_cast<Expr>(Guard->getThen()) : nullptr;
  const auto *Result = returnedValue(Items[2]);
  const auto *Deref = Result ? dyn_cast<UnaryOperator>(Result->IgnoreParenImpCasts()) : nullptr;
  return Reader && inlineRecordBorrow(*Reader) && Accessor && usesExactRecordRegion(*Accessor) &&
         !Accessor->isExternallyVisible() && Region->getNumArgs() == 1 &&
         directVariable(Region->getArg(0)) == Function.getParamDecl(0) &&
         Ctx.hasSameUnqualifiedType(Borrow->getType()->getPointeeType(),
                                    Function.getReturnType()->getPointeeType()) &&
         Missing && Missing->getOpcode() == UO_LNot && !Guard->getElse() &&
         !Guard->getInit() && !Guard->getConditionVariable() &&
         directVariable(Missing->getSubExpr()) == Native && Failure &&
         isa<CXXThrowExpr>(Failure->IgnoreImplicit()) &&
         Deref && Deref->getOpcode() == UO_Deref && directVariable(Deref->getSubExpr()) == Native;
}

// A body can be checked before its surrounding templates have instantiated.
// Register the exact cast provisionally and close every access to its layout
// after instantiation. The Python SDK address conversion remains checked.
class InlineRecordUseCheck : public RecursiveASTVisitor<InlineRecordUseCheck> {
  const SourceManager &SM;
  enum class Use { Other, Place, Destroy, Borrow, Read } Current = Use::Other;
  struct LayoutUses {
    llvm::SmallVector<const FunctionDecl *, 2> Borrows;
    bool Placement = false;
    bool Destruction = false;
    bool Unchecked = false;
  };
  llvm::DenseMap<const CXXRecordDecl *, LayoutUses> Layouts;
  llvm::SmallPtrSet<const DeclRefExpr *, 16> Calls;

  static Use bodyUse(const FunctionDecl &Fn) {
    if (Fn.isExternallyVisible() || !Fn.doesThisDeclarationHaveABody())
      return Use::Other;
    if (recordTemplate(Fn, "construct_record") && proveInlineRecordPlacement(Fn))
      return Use::Place;
    if (recordTemplate(Fn, "destroy_record") && adapterKind(Fn) == AdapterKind::DeallocEntry &&
        proveInlineRecordDestruction(Fn)) {
      llvm::SmallPtrSet<const Expr *, 8> Operations;
      if (proveAdapter(Fn, Operations))
        return Use::Destroy;
    }
    if (inlineRecordBorrow(Fn))
      return Use::Borrow;
    return isRecordValueBorrow(Fn) ? Use::Read : Use::Other;
  }

  static const CXXRecordDecl *accessLayout(const FunctionDecl &Fn) {
    if (recordTemplate(Fn, "record_data"))
      return recordPointee(Fn.getReturnType());
    if (recordTemplate(Fn, "record_native") && Fn.getNumParams() == 1)
      return recordPointee(Fn.getParamDecl(0)->getType());
    return nullptr;
  }

  void rejectLocalRecord(QualType Type) {
    const auto *Layout = Type->getAsCXXRecordDecl();
    if (Layout && Layout->getIdentifier() && Layout->getName() == "Record")
      Layouts[Layout->getCanonicalDecl()].Unchecked = true;
  }

public:
  explicit InlineRecordUseCheck(const SourceManager &SM) : SM(SM) {}
  bool shouldVisitTemplateInstantiations() const { return true; }

  bool TraverseDecl(Decl *D) {
    if (D && !isa<TranslationUnitDecl>(D) && SM.isInSystemHeader(D->getLocation()))
      return true;
    const auto Previous = Current;
    if (const auto *Fn = dyn_cast_or_null<FunctionDecl>(D))
      Current = bodyUse(*Fn);
    const bool Result = RecursiveASTVisitor::TraverseDecl(D);
    Current = Previous;
    return Result;
  }

  bool VisitFunctionDecl(FunctionDecl *Fn) {
    if (Fn->doesThisDeclarationHaveABody())
      if (const auto Borrow = inlineRecordBorrow(*Fn))
        Layouts[Borrow->Layout].Borrows.push_back(Fn);
    return true;
  }

  bool VisitMemberExpr(MemberExpr *Member) {
    const auto *Field = dyn_cast<FieldDecl>(Member->getMemberDecl());
    const auto *Layout = Field ? dyn_cast<CXXRecordDecl>(Field->getParent()) : nullptr;
    if (Layout && Layout->getIdentifier() && Layout->getName() == "Record") {
      auto &Uses = Layouts[Layout->getCanonicalDecl()];
      Uses.Placement |= Current == Use::Place;
      Uses.Destruction |= Current == Use::Destroy;
      Uses.Unchecked |= Current == Use::Other || Current == Use::Read;
    }
    return true;
  }

  bool VisitCallExpr(CallExpr *Call) {
    const auto *Fn = Call->getDirectCallee();
    if (!Fn || Fn->isExternallyVisible() || !accessLayout(*Fn))
      return true;
    const auto *Ref = dyn_cast<DeclRefExpr>(Call->getCallee()->IgnoreParenImpCasts());
    if (!Ref)
      return true;
    const bool SDKRegion = recordTemplate(*Fn, "record_data");
    if (Current == Use::Destroy || Current == Use::Read ||
        (Current == Use::Place && SDKRegion))
      Calls.insert(Ref);
    return true;
  }

  bool VisitDeclRefExpr(DeclRefExpr *Reference) {
    if (const auto *Fn = dyn_cast<FunctionDecl>(Reference->getDecl()))
      if (const auto *Layout = accessLayout(*Fn); Layout && !Calls.contains(Reference))
        Layouts[Layout].Unchecked = true;
    return true;
  }

  bool VisitVarDecl(VarDecl *Local) {
    rejectLocalRecord(Local->getType());
    return true;
  }

  bool VisitCXXConstructExpr(CXXConstructExpr *Construction) {
    rejectLocalRecord(Construction->getType());
    return true;
  }

  bool VisitInitListExpr(InitListExpr *Initialization) {
    rejectLocalRecord(Initialization->getType());
    return true;
  }

  bool VisitCXXNewExpr(CXXNewExpr *Allocation) {
    rejectLocalRecord(Allocation->getAllocatedType());
    return true;
  }

  void check(const llvm::SmallPtrSetImpl<const CXXRecordDecl *> &RelativeRecords,
             llvm::SmallVectorImpl<const Decl *> &Invalid) const {
    for (const auto &[Layout, Uses] : Layouts)
      if (!RelativeRecords.contains(Layout) || Uses.Unchecked || !Uses.Placement || !Uses.Destruction)
        Invalid.append(Uses.Borrows.begin(), Uses.Borrows.end());
  }
};

struct RecordRegionOperations {
  const CXXRecordDecl *Layout;
  const CXXStaticCastExpr *Cast;
  const CallExpr *Data;
  const CallExpr *Type;
};

static std::optional<RecordRegionOperations> recordRegionOperations(const FunctionDecl &Accessor) {
  if (!recordTemplate(Accessor, "record_data") || Accessor.isExternallyVisible() ||
      !usesExactRecordRegion(Accessor))
    return std::nullopt;
  const auto *Layout = recordPointee(Accessor.getReturnType());
  if (!Layout)
    return std::nullopt;
  const auto *Body = cast<CompoundStmt>(Accessor.getBody());
  const auto *Cast = cast<CXXStaticCastExpr>(returnedValue(Body->body_back())->IgnoreParenImpCasts());
  const auto *Data = directCall(Cast->getSubExpr());
  return RecordRegionOperations{Layout, Cast, Data, directCall(Data->getArg(1))};
}

// The exact accessor is checked against every incoming receiver after this
// translation unit has instantiated its wrappers. Missing roots and opaque
// paths invalidate the proof even if the SDK operations match locally.
class RecordReceiverProof : public RecursiveASTVisitor<RecordReceiverProof> {
  const ASTContext &Ctx;
  const SourceManager &SM;
  const FunctionDecl *Current = nullptr;

  struct Incoming {
    const FunctionDecl *Caller;
    bool SameReceiver;
  };
  struct Receiver {
    const FunctionDecl *Definition = nullptr;
    const CXXRecordDecl *Layout = nullptr;
    bool ConflictingRegistration = false;
    llvm::SmallVector<Incoming, 2> Calls;
  };
  llvm::DenseMap<const FunctionDecl *, Receiver> Receivers;
  llvm::DenseMap<const NamedDecl *, llvm::SmallVector<const DeclRefExpr *, 4>> References;
  llvm::SmallPtrSet<const DeclRefExpr *, 32> UsedReferences;
  llvm::SmallPtrSet<const DeclRefExpr *, 32> ParameterReads;
  llvm::SmallVector<const FunctionDecl *, 8> Accessors;
  llvm::SmallVector<const RelativeRecordRegistration *, 4> Registrations;
  llvm::SmallPtrSet<const DeclRefExpr *, 8> SpecSlotUses;
  llvm::SmallPtrSet<const DeclRefExpr *, 16> TypeMethodUses;
  llvm::DenseMap<const FunctionDecl *, const CXXRecordDecl *> Results;
  llvm::SmallPtrSet<const FunctionDecl *, 16> Active;

  bool isReceiver(const FunctionDecl &Fn) const {
    return Fn.getNumParams() &&
           (isCPythonPointer(Fn.getParamDecl(0)->getType(), SM, "_object") ||
            isCPythonPointer(Fn.getParamDecl(0)->getType(), SM, "_typeobject"));
  }

  bool onlyUsedBy(const NamedDecl &Declaration,
                  const llvm::SmallPtrSetImpl<const DeclRefExpr *> &Allowed) const {
    const auto It = References.find(cast<NamedDecl>(Declaration.getCanonicalDecl()));
    return It != References.end() && llvm::all_of(It->second, [&](const DeclRefExpr *Reference) {
      return Allowed.contains(Reference);
    });
  }

  void registerReceiver(const DeclRefExpr *Reference, const FunctionDecl &Fn,
                        const CXXRecordDecl *Layout) {
    if (!isReceiver(Fn) || Fn.isExternallyVisible())
      return;
    if (Reference)
      UsedReferences.insert(Reference);
    auto &Receiver = Receivers[Fn.getCanonicalDecl()];
    Receiver.ConflictingRegistration |= Receiver.Layout && Receiver.Layout != Layout;
    Receiver.Layout = Layout;
  }

  void registerMethod(const DeclRefExpr &Reference, const FunctionDecl &Entry,
                      const CXXRecordDecl *Layout) {
    llvm::SmallPtrSet<const Expr *, 8> Operations;
    if (!declaresFastcallEntry(Entry) || !proveFastcallEntry(Entry, Operations))
      return;
    const DeclRefExpr *Dispatch = nullptr;
    for (const Expr *Operation : Operations)
      if (const auto *Address = addressExpression(Operation))
        Dispatch = sdkSlotReference(Address);
    const auto *Fn = Dispatch ? dyn_cast<FunctionDecl>(Dispatch->getDecl()) : nullptr;
    if (!Fn || !isReceiver(*Fn) || Fn->isExternallyVisible())
      return;
    registerReceiver(&Reference, Entry, Layout);
    UsedReferences.insert(Dispatch);
    if (Reference.hasExplicitTemplateArgs() && Reference.getNumTemplateArgs() == 1) {
      const auto &Argument = Reference.getTemplateArgs()[0];
      const Expr *Written = nullptr;
      if (Argument.getArgument().getKind() == TemplateArgument::Expression)
        Written = Argument.getSourceExpression();
      if (Argument.getArgument().getKind() == TemplateArgument::Declaration)
        Written = Argument.getSourceDeclExpression();
      if (const auto *Ref = sdkSlotReference(Written); Ref &&
          Ref->getDecl()->getCanonicalDecl() == Fn->getCanonicalDecl())
        UsedReferences.insert(Ref);
    }
    Receivers[Fn->getCanonicalDecl()].Calls.push_back({Entry.getCanonicalDecl(), true});
  }

  void registerTable(const RelativeRecordRegistration &Registration) {
    const auto &Slots = *Registration.Slots;
    if (Slots.isExternallyVisible() || !onlyUsedBy(Slots, SpecSlotUses))
      return;
    const auto *Entries = initializedList(Slots);
    for (const Expr *Item : Entries->inits()) {
      const auto *Entry = dyn_cast<InitListExpr>(Item->IgnoreParenImpCasts());
      if (!Entry || Entry->getNumInits() != 2)
        continue;
      const auto *Reference = sdkSlotReference(Entry->getInit(1));
      if (!Reference)
        continue;
      const auto *ID = Entry->getInit(0);
      if (const auto *Fn = dyn_cast<FunctionDecl>(Reference->getDecl())) {
        if ((exactSlotID(ID, 52, SM) && declaresRelativeRecordDestructor(*Fn)) ||
            (exactSlotID(ID, 65, SM) && declaresConstructorSlot(*Fn)))
          registerReceiver(Reference, *Fn, Registration.Layout);
      } else if (const auto *Methods = dyn_cast<VarDecl>(Reference->getDecl());
                 Methods && !Methods->isExternallyVisible() && exactSlotID(ID, 64, SM) &&
                 onlyUsedBy(*Methods, TypeMethodUses)) {
        const auto *List = initializedList(*Methods);
        if (!List)
          continue;
        for (const Expr *Item : List->inits()) {
          const auto *Method = dyn_cast<InitListExpr>(Item->IgnoreParenImpCasts());
          if (!Method || Method->getNumInits() != 4 ||
              tableInteger(Method->getInit(2), Ctx) != 0x282)
            continue;
          const auto *Ref = dyn_cast_or_null<DeclRefExpr>(sdkOpaqueOperand(Method->getInit(1)));
          const auto *Fn = Ref ? dyn_cast<FunctionDecl>(Ref->getDecl()) : nullptr;
          if (Fn)
            registerMethod(*Ref, *Fn, Registration.Layout);
        }
      }
    }
  }

  const CXXRecordDecl *resolve(const FunctionDecl *Fn) {
    if (!Fn)
      return nullptr;
    if (const auto It = Results.find(Fn); It != Results.end())
      return It->second;
    if (!Active.insert(Fn).second)
      return nullptr;
    const auto It = Receivers.find(Fn);
    const auto *Layout = static_cast<const CXXRecordDecl *>(nullptr);
    if (It != Receivers.end() && It->second.Definition && !Fn->isExternallyVisible() &&
        !It->second.ConflictingRegistration && onlyUsedBy(*Fn, UsedReferences)) {
      const auto &Entry = It->second;
      const auto *Param = Entry.Definition->getParamDecl(0);
      if (!References.contains(Param) || onlyUsedBy(*Param, ParameterReads)) {
        Layout = Entry.Layout;
        for (const auto &Call : Entry.Calls) {
          const auto *Caller = Call.SameReceiver ? resolve(Call.Caller) : nullptr;
          if (!Caller || (Layout && Layout != Caller)) {
            Layout = nullptr;
            break;
          }
          Layout = Caller;
        }
      }
    }
    Active.erase(Fn);
    Results.try_emplace(Fn, Layout);
    return Layout;
  }

public:
  RecordReceiverProof(const ASTContext &Ctx,
                      ArrayRef<RelativeRecordRegistration> Verified)
      : Ctx(Ctx), SM(Ctx.getSourceManager()) {
    for (const auto &Registration : Verified) {
      Registrations.push_back(&Registration);
      SpecSlotUses.insert(Registration.Use);
      const auto *Entries = initializedList(*Registration.Slots);
      if (!Entries)
        continue;
      for (const Expr *Item : Entries->inits())
        if (const auto *Entry = dyn_cast<InitListExpr>(Item->IgnoreParenImpCasts());
            Entry && Entry->getNumInits() == 2 && exactSlotID(Entry->getInit(0), 64, SM))
          if (const auto *Ref = sdkSlotReference(Entry->getInit(1)))
            TypeMethodUses.insert(Ref);
    }
  }

  bool shouldVisitTemplateInstantiations() const { return true; }

  bool TraverseDecl(Decl *D) {
    if (D && !isa<TranslationUnitDecl>(D) && SM.isInSystemHeader(D->getLocation()))
      return true;
    const auto *Previous = Current;
    if (const auto *Fn = dyn_cast_or_null<FunctionDecl>(D))
      Current = Fn;
    const bool Ret = RecursiveASTVisitor::TraverseDecl(D);
    Current = Previous;
    return Ret;
  }

  bool VisitFunctionDecl(FunctionDecl *Fn) {
    if (Fn->doesThisDeclarationHaveABody() && !Fn->isDependentContext() && isReceiver(*Fn)) {
      Receivers[Fn->getCanonicalDecl()].Definition = Fn;
      if (recordRegionOperations(*Fn))
        Accessors.push_back(Fn);
    }
    return true;
  }

  bool VisitDeclRefExpr(DeclRefExpr *Ref) {
    const auto *Target = Ref->getDecl();
    if (const auto *Param = dyn_cast<ParmVarDecl>(Target)) {
      if (Current && isReceiver(*Current) && Param == Current->getParamDecl(0))
        References[Param].push_back(Ref);
    } else if (const auto *Fn = dyn_cast<FunctionDecl>(Target); Fn && isReceiver(*Fn)) {
      References[Fn->getCanonicalDecl()].push_back(Ref);
    } else if (const auto *Table = dyn_cast<VarDecl>(Target); Table && tableDeclaration(*Table)) {
      References[Table->getCanonicalDecl()].push_back(Ref);
    }
    return true;
  }

  bool VisitImplicitCastExpr(ImplicitCastExpr *Cast) {
    if (Cast->getCastKind() == CK_LValueToRValue)
      if (const auto *Ref = dyn_cast<DeclRefExpr>(Cast->getSubExpr()->IgnoreParens()))
        ParameterReads.insert(Ref);
    return true;
  }

  bool VisitCallExpr(CallExpr *Call) {
    const auto *Callee = Call->getDirectCallee();
    const auto *Ref = dyn_cast<DeclRefExpr>(Call->getCallee()->IgnoreParenImpCasts());
    if (!Callee || !Ref || !Call->getNumArgs() || !isReceiver(*Callee))
      return true;
    UsedReferences.insert(Ref);
    const auto *Caller = Current && isReceiver(*Current) ? Current : nullptr;
    const auto *First = Caller ? Caller->getParamDecl(0) : nullptr;
    const bool Forwards = First && directVariable(Call->getArg(0)) == First &&
                          Ctx.hasSameUnqualifiedType(First->getType(), Callee->getParamDecl(0)->getType());
    const bool Allocates = Caller && recordRegionOperations(*Callee) &&
                           recordTemplate(*Caller, "construct_record") && proveInlineRecordPlacement(*Caller);
    Receivers[Callee->getCanonicalDecl()].Calls.push_back(
        {Caller ? Caller->getCanonicalDecl() : nullptr, Forwards || Allocates});
    return true;
  }

  void check(llvm::SmallVectorImpl<const Decl *> &Invalid) {
    for (const auto *Registration : Registrations)
      registerTable(*Registration);
    for (const auto *Accessor : Accessors) {
      const auto Operations = recordRegionOperations(*Accessor);
      if (resolve(Accessor->getCanonicalDecl()) != Operations->Layout)
        Invalid.push_back(Accessor);
    }
  }
};

class DirectFreshClaimAdoptions
    : public RecursiveASTVisitor<DirectFreshClaimAdoptions> {
  const ASTContext &Ctx;
  llvm::SmallPtrSetImpl<const Expr *> &Operations;

public:
  DirectFreshClaimAdoptions(const FunctionDecl &Function,
                            llvm::SmallPtrSetImpl<const Expr *> &Operations)
      : Ctx(Function.getASTContext()), Operations(Operations) {}

  bool VisitCXXConstructExpr(CXXConstructExpr *Construction) {
    const auto *Ctor = Construction->getConstructor();
    if (!Ctor || Ctor->isCopyOrMoveConstructor() || Construction->getNumArgs() != 1)
      return true;
    const auto *Acquire = directCall(Construction->getArg(0));
    if (!Acquire || !isCPythonPointer(Acquire->getType(), Ctx.getSourceManager(), "_object"))
      return true;
    const auto *Adapter = Acquire->getDirectCallee();
    if (!Adapter)
      return true;
    const AdapterKind Kind = adapterKind(*Adapter);
    switch (Kind) {
    case AdapterKind::Allocate:
    case AdapterKind::WriteNumber:
    case AdapterKind::WriteUTF8:
    case AdapterKind::WriteFilesystemUTF8:
    case AdapterKind::WriteUTF16:
    case AdapterKind::ReadNamedAttribute:
      break;
    default: {
      llvm::SmallPtrSet<const Expr *, 8> Verified;
      if (proveRegisteredTypeReturn(*Adapter, Verified) &&
          ownerMethod(*Ctor, Acquire->getType()) == OwnerMethod::Adopt &&
          isProvenOwner(*Ctor->getParent()))
        Operations.insert(Construction);
      return true;
    }
    }

    // The verified adapter creates a fresh claim with its own attached-state
    // guard. Only the directly enclosing adoption consumes that claim.
    // The adapter call, inputs, and any later release remain subject to their
    // ordinary checks.
    if (ownerMethod(*Ctor, Acquire->getType()) == OwnerMethod::Adopt &&
        isProvenOwner(*Ctor->getParent()) && hasProvenCPythonAdapter(*Adapter)) {
      Operations.insert(Construction);
      if (Kind == AdapterKind::Allocate)
        Operations.insert(Acquire);
    }
    return true;
  }
};

} // namespace

void collectClosedReferenceOperations(
    const FunctionDecl &Function, llvm::SmallPtrSetImpl<const Expr *> &Out) {
  if (declaresConstructorSlot(Function))
    proveConstructorSlotReturns(Function, Out);
  if (declaresFastcallEntry(Function))
    proveFastcallEntry(Function, Out);
  if (declaresCPythonAdapter(Function)) {
    if (proveAdapter(Function, Out) && adapterKind(Function) == AdapterKind::DeallocEntry)
      if (const auto *Destroy = proveInlineRecordDestruction(Function))
        Out.insert(Destroy);
    return;
  }
  collectGCOperations(Function, Out);
  collectModuleInitialization(Function, Out);
  if (!proveRegisteredTypeReturn(Function, Out))
    proveLocalTypeRegistration(Function, Out);
  OwnerPresenceChecks(Out).TraverseStmt(Function.getBody());
  DirectFreshClaimAdoptions(Function, Out).TraverseStmt(Function.getBody());
  for (const auto &Claim : dispatchClaims(Function))
    Out.insert(Claim.Construction);
  if (const auto Claim = ownedListConversion(Function))
    Out.insert(Claim->Construction);
  if (const auto *Placement = proveInlineRecordPlacement(Function))
    Out.insert(Placement);
  if (const auto Borrow = inlineRecordBorrow(Function)) {
    Out.insert(Borrow->Launder);
    Out.insert(Borrow->Address);
  }
  if (const auto Region = recordRegionOperations(Function)) {
    Out.insert(Region->Cast);
    Out.insert(Region->Data);
    Out.insert(Region->Type);
  }
  MethodEntryOperands(Out).TraverseStmt(Function.getBody());
  AttachedLiteralErrors(Function.getASTContext(), Out).TraverseStmt(Function.getBody());
  proveReturningAdoption(Function, Out);
  // The enclosing function's visitor also reaches the local class's methods.
  // Model those calls only when the whole stack scope is verified.
  if (const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody()); Body && Body->size() == 3) {
    const auto *Statement = dyn_cast<DeclStmt>(Body->body_front());
    const auto *Record = Statement && Statement->isSingleDecl()
                             ? dyn_cast<CXXRecordDecl>(Statement->getSingleDecl()) : nullptr;
    if (Record)
      if (const auto Scope = scopedThreadOperation(
              *Record, hasMarker(*Record, "safe_cxx.cpython.thread_attach_scope"))) {
        Out.insert(Scope->Save);
        Out.insert(Scope->Restore);
      }
  }
  if (const auto *Body = dyn_cast_or_null<CompoundStmt>(Function.getBody());
      Body && (Body->size() == 6 || Body->size() == 9)) {
    for (const Stmt *Item : Body->body()) {
      const auto *Statement = dyn_cast<DeclStmt>(Item);
      const auto *Record = Statement && Statement->isSingleDecl()
                               ? dyn_cast<CXXRecordDecl>(Statement->getSingleDecl()) : nullptr;
      if (Record)
        proveScopedObjectLock(*Record, Out);
    }
  }
  if (const auto *Method = dyn_cast<CXXMethodDecl>(&Function)) {
    if (const auto Fields = bufferFields(*Method->getParent())) {
      llvm::SmallPtrSet<const Expr *, 8> Operations;
      const auto *Ctor = dyn_cast<CXXConstructorDecl>(Method);
      const auto *Dtor = dyn_cast<CXXDestructorDecl>(Method);
      const bool Proved = (Dtor && releaseBuffer(*Dtor, *Fields, Operations)) ||
          (Fields->Flags ? ((Ctor && acquireBuffer(*Ctor, *Fields, Operations)) ||
                            proveBufferMetadata(*Method, *Fields, Operations) ||
                            proveContiguousBufferBytes(*Method, *Fields, Operations) ||
                            proveBufferOrigin(*Method, *Fields, Operations) ||
                            proveStridedBufferElement(*Method, *Fields, Operations))
                         : acquireMemoryviewInput(*Method, *Fields, Operations));
      if (Proved)
        Out.insert(Operations.begin(), Operations.end());
    }
    const bool Attach = hasMarker(*Method->getParent(), "safe_cxx.cpython.thread_attach_scope");
    if (const auto *Storage = Attach ? threadAttachField(*Method->getParent()) :
                                      threadDetachField(*Method->getParent())) {
      // Local class members can be checked before the enclosing function is
      // complete. Its stack scope and paired operations are checked at TU end.
      if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(Method)) {
        if (const auto *Save = saveThreadState(*Ctor, *Storage, Attach))
          Out.insert(Save);
      } else if (const auto *Dtor = dyn_cast<CXXDestructorDecl>(Method)) {
        if (const auto *Restore = restoreThreadState(*Dtor, *Storage, Attach))
          Out.insert(Restore);
      }
    }
    if (const auto *Storage = objectLockField(*Method->getParent()))
      proveObjectLockMember(*Method, *Storage, Out);
    const FieldDecl *Storage = ownerField(*Method->getParent());
    if (!Storage)
      Storage = moduleReferenceField(*Method->getParent());
    llvm::SmallPtrSet<const Expr *, 4> Operations;
    if (Storage && proveOwnerMethod(*Method, *Storage, Operations))
      Out.insert(Operations.begin(), Operations.end());
  }
  proveSequence(Function, Out);
}

bool declaresCPythonStaticRegistration(const VarDecl &Var) {
  return tableDeclaration(Var);
}

bool hasProvenCPythonStaticInitializer(const VarDecl &Var) {
  llvm::SmallPtrSet<const DeclRefExpr *, 8> References;
  return proveCPythonStaticTable(Var, References);
}

bool declaresCPythonGCTraversal(const FunctionDecl &Fn) {
  return hasMarker(Fn, "safe_cxx.cpython.gc_traverse");
}

bool hasProvenCPythonGCTraversal(const FunctionDecl &Fn) {
  llvm::SmallPtrSet<const Expr *, 8> Operations;
  return collectGCOperations(Fn, Operations);
}

namespace {

bool isPublicDetachCall(const FunctionDecl *Fn) {
  return Fn && hasMarker(*Fn, "safe_cxx.cpython.public_detached_call");
}

bool isPublicAttachCall(const FunctionDecl *Fn) {
  return Fn && hasMarker(*Fn, "safe_cxx.cpython.public_attached_call");
}

bool isNativeProofFactory(const FunctionDecl *Fn) {
  return Fn && hasMarker(*Fn, "safe_cxx.cpython.prove_native_function");
}

bool hasClosedNativeDispatch(const FunctionDecl &Fn) {
  const auto *Method = dyn_cast<CXXMethodDecl>(&Fn);
  return !Method || !Method->isVirtual() || Method->hasAttr<FinalAttr>() ||
         Method->getParent()->hasAttr<FinalAttr>();
}

const FunctionDecl *nativeProofTarget(QualType Type,
                                      const CXXMethodDecl **ProofFactory = nullptr,
                                      const CXXConstructorDecl **ProofConstructor = nullptr) {
  const auto *Record = Type.getNonReferenceType()->getAsCXXRecordDecl();
  const auto *Proof = Record ? dyn_cast_or_null<ClassTemplateSpecializationDecl>(Record->getDefinition()) : nullptr;
  if (!Proof || !hasMarker(*Proof, "safe_cxx.cpython.native_function_proof") ||
      !Proof->hasAttr<FinalAttr>() || Proof->isUnion() || Proof->getNumBases() || !Proof->field_empty() ||
      Proof->friend_begin() != Proof->friend_end() || Proof->getTemplateArgs().size() != 1 ||
      Proof->getTemplateArgs()[0].getKind() != TemplateArgument::Declaration)
    return nullptr;
  const auto *Target = dyn_cast<FunctionDecl>(Proof->getTemplateArgs()[0].getAsDecl());
  if (!Target || !hasClosedNativeDispatch(*Target))
    return nullptr;
  const CXXConstructorDecl *Constructor = nullptr;
  const CXXDestructorDecl *Destructor = nullptr;
  const CXXMethodDecl *Factory = nullptr;
  for (const Decl *D : Proof->decls()) {
    if (D->isImplicit() || isa<AccessSpecDecl>(D))
      continue;
    const auto *Method = dyn_cast<CXXMethodDecl>(D);
    if (!Method)
      return nullptr;
    if (Method->isDeleted())
      continue;
    if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(Method);
        Ctor && !Constructor && Ctor->getAccess() == AS_private && Ctor->getNumParams() == 0) {
      Constructor = Ctor;
    } else if (const auto *Dtor = dyn_cast<CXXDestructorDecl>(Method); Dtor && !Destructor) {
      const auto *Definition = Dtor->getBody() ? Dtor : Dtor->getTemplateInstantiationPattern();
      const auto *Body = Definition ? dyn_cast_or_null<CompoundStmt>(Definition->getBody()) : nullptr;
      if (Dtor->isTrivial() || !Body || !Body->body_empty())
        return nullptr;
      Destructor = Dtor;
    } else if (!Factory && Method->isStatic() && Method->getNumParams() == 0 &&
               isNativeProofFactory(Method)) {
      Factory = Method;
    } else {
      return nullptr;
    }
  }
  if (!Constructor || !Destructor || !Factory || Proof->hasSimpleCopyConstructor() ||
      Proof->hasSimpleMoveConstructor())
    return nullptr;
  if (ProofFactory)
    *ProofFactory = Factory;
  if (ProofConstructor)
    *ProofConstructor = Constructor;
  return Target->getCanonicalDecl();
}

bool constructsNativeProof(const FunctionDecl &Factory, const CXXConstructorDecl &Constructor) {
  const auto *Body = dyn_cast_or_null<CompoundStmt>(Factory.getBody());
  const auto *Value = Body && Body->size() == 1 ? returnedValue(Body->body_front()) : nullptr;
  const auto *Init = Value ? dyn_cast<CXXConstructExpr>(Value->IgnoreImplicit()) : nullptr;
  if (!Init && Value)
    Init = returnedClaimConstruction(Body->body_front());
  const auto *CtorBody = dyn_cast_or_null<CompoundStmt>(Constructor.getBody());
  return Init && Init->getNumArgs() == 0 && CtorBody && CtorBody->body_empty() &&
         Constructor.getNumCtorInitializers() == 0 &&
         Init->getConstructor()->getCanonicalDecl() == Constructor.getCanonicalDecl();
}

class DetachedNativeEffects : public RecursiveASTVisitor<DetachedNativeEffects> {
  llvm::SmallPtrSet<const FunctionDecl *, 16> Checked;
  llvm::SmallPtrSet<const FunctionDecl *, 4> Proven;

public:
  void trust(const FunctionDecl *Fn) { Proven.insert(Fn); }

  bool check(const FunctionDecl *Fn) {
    if (!Fn || Fn->isDependentContext() || isPublicDetachCall(Fn) || isPublicAttachCall(Fn) ||
        inCPythonHeaders(Fn->getASTContext().getSourceManager(), Fn->getLocation()))
      return false;
    if (Fn->getBuiltinID())
      return true;
    if (!hasClosedNativeDispatch(*Fn))
      return false;
    if (Proven.contains(Fn->getCanonicalDecl()))
      return true;
    const FunctionDecl *Definition = nullptr;
    const auto *Body = Fn->getBody(Definition);
    if (!Body)
      return false;
    if (!Checked.insert(Fn->getCanonicalDecl()).second)
      return true;
    if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(Definition))
      for (const auto *Init : Ctor->inits())
        if (!TraverseStmt(Init->getInit()))
          return false;
    if (const auto *Dtor = dyn_cast<CXXDestructorDecl>(Definition)) {
      // Compiler-generated member/base teardown may call a destructor even
      // when the written destructor body is empty.
      const auto *Owner = Dtor->getParent();
      for (const auto &Base : Owner->bases())
        if (!checkTeardown(Base.getType(), Dtor->getASTContext()))
          return false;
      for (const auto *Field : Owner->fields())
        if (!checkTeardown(Field->getType(), Dtor->getASTContext()))
          return false;
    }
    return TraverseStmt(const_cast<Stmt *>(Body));
  }

  bool checkTeardown(QualType Type, const ASTContext &Ctx) {
    const auto *Record = Ctx.getBaseElementType(Type)->getAsCXXRecordDecl();
    return !Record || (Record->hasDefinition() &&
                       (Record->hasTrivialDestructor() || check(Record->getDestructor())));
  }

  bool VisitCallExpr(const CallExpr *Call) { return check(Call->getDirectCallee()); }

  bool VisitCXXConstructExpr(const CXXConstructExpr *Construction) {
    const auto *Ctor = Construction->getConstructor();
    return Ctor->isTrivial() || check(Ctor);
  }

  bool VisitVarDecl(const VarDecl *Variable) {
    return checkTeardown(Variable->getType(), Variable->getASTContext());
  }

  bool VisitCXXBindTemporaryExpr(const CXXBindTemporaryExpr *Temporary) {
    const auto *Dtor = Temporary->getTemporary()->getDestructor();
    return Dtor->isTrivial() || check(Dtor);
  }

  bool VisitDeclRefExpr(const DeclRefExpr *Reference) {
    const auto *Variable = dyn_cast<VarDecl>(Reference->getDecl());
    return !Variable || !inCPythonHeaders(Variable->getASTContext().getSourceManager(),
                                          Variable->getLocation());
  }
};

class PublicDetachUses : public RecursiveASTVisitor<PublicDetachUses> {
  const SourceManager &SM;
  llvm::SmallVectorImpl<const Decl *> &Invalid;
  llvm::SmallPtrSet<const Expr *, 16> DirectCalls;
  llvm::SmallVector<std::pair<const Expr *, const FunctionDecl *>, 16> References;

public:
  PublicDetachUses(const SourceManager &SM, llvm::SmallVectorImpl<const Decl *> &Invalid)
      : SM(SM), Invalid(Invalid) {}
  bool shouldVisitTemplateInstantiations() const { return true; }

  bool TraverseDecl(Decl *D) {
    if (D && !isa<TranslationUnitDecl>(D) && SM.isInSystemHeader(D->getLocation()))
      return true;
    return RecursiveASTVisitor::TraverseDecl(D);
  }

  bool VisitCallExpr(const CallExpr *Call) {
    const auto *Adapter = Call->getDirectCallee();
    const bool Attach = isPublicAttachCall(Adapter);
    if (!Attach && !isPublicDetachCall(Adapter) && !isNativeProofFactory(Adapter))
      return true;
    DirectCalls.insert(Call->getCallee()->IgnoreParenImpCasts());
    if (isNativeProofFactory(Adapter)) {
      const CXXMethodDecl *Factory = nullptr;
      const CXXConstructorDecl *Constructor = nullptr;
      const auto *Target = nativeProofTarget(Call->getType(), &Factory, &Constructor);
      if (!Target || Factory->getCanonicalDecl() != Adapter->getCanonicalDecl() ||
          !constructsNativeProof(*Factory, *Constructor) ||
          !DetachedNativeEffects().check(Target))
        Invalid.push_back(Factory ? static_cast<const Decl *>(Factory->getParent()) : Adapter);
      return true;
    }
    if (Call->getNumArgs() == 0) {
      Invalid.push_back(Adapter);
      return true;
    }
    const auto *Body = dyn_cast_or_null<CompoundStmt>(Adapter->getBody());
    const auto *Local = Body && !Body->body_empty() ? dyn_cast<DeclStmt>(Body->body_front()) : nullptr;
    const auto *Guard = Local && Local->isSingleDecl() ? dyn_cast<CXXRecordDecl>(Local->getSingleDecl()) : nullptr;
    const Expr *Argument = Call->getArg(0)->IgnoreImplicit();
    const auto *Lambda = dyn_cast<LambdaExpr>(Argument->IgnoreParens());
    const auto *Named = dyn_cast<DeclRefExpr>(Argument->IgnoreParenImpCasts());
    const auto *Callable = Lambda ? Lambda->getCallOperator() :
                           Named ? dyn_cast<FunctionDecl>(Named->getDecl()) : nullptr;
    const auto Result = Adapter->getReturnType();
    DetachedNativeEffects Effects;
    for (unsigned I = 1; I < Call->getNumArgs(); ++I)
      if (const auto *Target = nativeProofTarget(Call->getArg(I)->getType()))
        Effects.trust(Target);
    if ((!Result->isVoidType() && !Result->isArithmeticType() && !Result->isEnumeralType()) ||
        !Guard || !scopedThreadOperation(*Guard, Attach) ||
        (Attach ? (!Callable || !Callable->getDefinition()) : !Effects.check(Callable)))
      Invalid.push_back(Lambda ? static_cast<const Decl *>(Lambda->getLambdaClass()) :
                        Guard ? static_cast<const Decl *>(Guard) : Adapter);
    return true;
  }

  bool VisitDeclRefExpr(const DeclRefExpr *Reference) {
    const auto *Fn = dyn_cast<FunctionDecl>(Reference->getDecl());
    if (isPublicDetachCall(Fn) || isPublicAttachCall(Fn) || isNativeProofFactory(Fn))
      References.emplace_back(Reference, Fn);
    return true;
  }

  bool VisitMemberExpr(const MemberExpr *Reference) {
    const auto *Fn = dyn_cast<FunctionDecl>(Reference->getMemberDecl());
    if (isNativeProofFactory(Fn))
      References.emplace_back(Reference, Fn);
    return true;
  }

  void check() const {
    for (const auto &[Reference, Fn] : References)
      if (!DirectCalls.contains(Reference))
        Invalid.push_back(Fn);
  }
};

} // namespace

void collectInvalidCPythonRegistrations(const ASTContext &Ctx,
                                       llvm::SmallVectorImpl<const Decl *> &Out) {
  CPythonRegistrationCheck Check(Ctx.getSourceManager());
  Check.TraverseDecl(Ctx.getTranslationUnitDecl());
  llvm::SmallVector<RelativeRecordRegistration, 8> Registrations;
  Check.check(Ctx, Out, Registrations);
  llvm::SmallPtrSet<const CXXRecordDecl *, 8> RelativeRecords;
  for (const auto &Registration : Registrations)
    RelativeRecords.insert(Registration.Layout);
  InlineRecordUseCheck Records(Ctx.getSourceManager());
  Records.TraverseDecl(Ctx.getTranslationUnitDecl());
  Records.check(RelativeRecords, Out);
  // Check accessors even when no matching type table was registered.
  if (Check.hasRecordAccessor()) {
    RecordReceiverProof Receivers(Ctx, Registrations);
    Receivers.TraverseDecl(Ctx.getTranslationUnitDecl());
    Receivers.check(Out);
  }
  PublicDetachUses Detach(Ctx.getSourceManager(), Out);
  Detach.TraverseDecl(Ctx.getTranslationUnitDecl());
  Detach.check();
}

} // namespace clang::safe_cxx::cpython
