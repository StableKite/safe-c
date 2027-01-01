// RUN: rm -rf %t && split-file %s %t
// RUN: %clang_cc1 -std=c++20 -fsafe-cxx -fsafe-c-bounds=proven -fsyntax-only -isystem %t/sdk %t/use.cpp
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsafe-c-bounds=proven -fsyntax-only -isystem %t/sdk -DINVALID=1 -ferror-limit=0 %t/use.cpp 2>&1 | FileCheck %t/use.cpp

//--- sdk/Python.h
#pragma once
#include "object.h"
#include "abstract.h"
#include "pyerrors.h"
#include "pystate.h"
#include "typeslots.h"

//--- sdk/object.h
#pragma once
struct _object;
struct _typeobject;
using PyObject = _object;
using PyTypeObject = _typeobject;
using allocfunc = PyObject *(*)(PyTypeObject *, __PTRDIFF_TYPE__);
using freefunc = void (*)(void *);
using setattrofunc = int (*)(PyObject *, PyObject *, PyObject *);
extern "C" {
extern PyTypeObject PyType_Type;
}
extern "C" int PyType_Check(PyObject *);
extern "C" void *PyType_GetSlot(PyTypeObject *, int);

//--- sdk/abstract.h
#pragma once
extern "C" PyObject *PyObject_Vectorcall(PyObject *, PyObject *const *, __SIZE_TYPE__, PyObject *);
extern "C" PyObject *PyObject_VectorcallMethod(PyObject *, PyObject *const *, __SIZE_TYPE__, PyObject *);

//--- sdk/pyerrors.h
#pragma once
extern "C" PyObject *PyExc_SystemError;
extern "C" void PyErr_SetString(PyObject *, const char *);

//--- sdk/pystate.h
#pragma once
using PyThreadState = struct _ts;
extern "C" PyThreadState *PyThreadState_Get();

//--- sdk/typeslots.h
#pragma once
#define Py_tp_alloc 47
#define Py_tp_setattro 69
#define Py_tp_free 74

//--- use.cpp
#include <Python.h>

#define ONE [[clang::annotate("safe_cxx.cpython.call_one")]]
#define METHOD [[clang::annotate("safe_cxx.cpython.method_no_args")]]
#define SLOT [[clang::annotate("safe_cxx.cpython.type_slot")]]
#define ALLOC [[clang::annotate("safe_cxx.cpython.allocate")]]
#define SET_TYPE [[clang::annotate("safe_cxx.cpython.set_type_attribute")]]

ONE PyObject *call_one_arg(PyObject *Callable, PyObject *Argument) {
  return PyObject_Vectorcall(Callable, &Argument, 1, nullptr);
}

METHOD PyObject *call_named_method(PyObject *Object, PyObject *Name) {
  return PyObject_VectorcallMethod(Name, &Object, 1, nullptr);
}

SLOT allocfunc allocation_slot(PyTypeObject *Type) {
  return reinterpret_cast<allocfunc>(PyType_GetSlot(Type, Py_tp_alloc));
}

ALLOC PyObject *allocate(PyTypeObject *Type) {
  const auto Allocate = allocation_slot(Type);
  if (!Allocate) {
    PyErr_SetString(PyExc_SystemError, "missing allocation slot");
    return nullptr;
  }
  return Allocate(Type, 0);
}

SLOT setattrofunc attribute_setter_slot(PyTypeObject *Type) {
  return reinterpret_cast<setattrofunc>(PyType_GetSlot(Type, Py_tp_setattro));
}

SET_TYPE int set_type_attribute(PyObject *Type, PyObject *Key, PyObject *Value) {
  (void) PyThreadState_Get();
  if (!Type || !(PyType_Check)(Type) || !Key) {
    PyErr_SetString(PyExc_SystemError, "invalid setter arguments");
    return -1;
  }
  const auto Set = attribute_setter_slot(&PyType_Type);
  if (!Set) {
    PyErr_SetString(PyExc_SystemError, "missing setter slot");
    return -1;
  }
  return Set(Type, Key, Value);
}

#ifdef INVALID
// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython call or slot adapter
ONE PyObject *too_many(PyObject *Callable, PyObject *Argument) {
  return PyObject_Vectorcall(Callable, &Argument, 2, nullptr);
}

// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython call or slot adapter
ONE PyObject *has_keywords(PyObject *Callable, PyObject *Argument) {
  return PyObject_Vectorcall(Callable, &Argument, 1, Callable);
}

// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython call or slot adapter
SLOT freefunc incompatible_slot(PyTypeObject *Type) {
  return reinterpret_cast<freefunc>(PyType_GetSlot(Type, Py_tp_alloc));
}

// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython call or slot adapter
SLOT allocfunc literal_slot(PyTypeObject *Type) {
  return reinterpret_cast<allocfunc>(PyType_GetSlot(Type, 47));
}

// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython call or slot adapter
ALLOC PyObject *unchecked_slot_call(PyTypeObject *Type) {
  const auto Allocate = allocation_slot(Type);
  if (!Type) {
    PyErr_SetString(PyExc_SystemError, "missing type");
    return nullptr;
  }
  return Allocate(Type, 0);
}

PyObject *unknown_ownership(PyObject *Callable, PyObject *Argument) {
  // CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}without a proven ownership transition
  return call_one_arg(Callable, Argument);
}

// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython call or slot adapter
SET_TYPE int unchecked_type(PyObject *Type, PyObject *Key, PyObject *Value) {
  (void) PyThreadState_Get();
  if (!Type || (PyType_Check)(Type) || !Key) {
    PyErr_SetString(PyExc_SystemError, "invalid setter arguments");
    return -1;
  }
  const auto Set = attribute_setter_slot(&PyType_Type);
  if (!Set) {
    PyErr_SetString(PyExc_SystemError, "missing setter slot");
    return -1;
  }
  return Set(Type, Key, Value);
}

// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython call or slot adapter
SET_TYPE int swapped_setter_arguments(PyObject *Type, PyObject *Key, PyObject *Value) {
  (void) PyThreadState_Get();
  if (!Type || !(PyType_Check)(Type) || !Key) {
    PyErr_SetString(PyExc_SystemError, "invalid setter arguments");
    return -1;
  }
  const auto Set = attribute_setter_slot(&PyType_Type);
  if (!Set) {
    PyErr_SetString(PyExc_SystemError, "missing setter slot");
    return -1;
  }
  return Set(Key, Type, Value);
}
#endif
