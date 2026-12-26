// RUN: rm -rf %t && split-file %s %t
// RUN: %clang_cc1 -std=c++20 -fsafe-cxx -fsafe-c-bounds=proven -fsyntax-only -isystem %t/sdk %t/use.cpp
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsafe-c-bounds=proven -fsyntax-only -isystem %t/sdk -DINVALID=1 -ferror-limit=0 %t/use.cpp 2>&1 | FileCheck %t/use.cpp

//--- sdk/Python.h
#pragma once
#include "object.h"
#include "typeslots.h"

//--- sdk/object.h
#pragma once
struct _object;
struct _typeobject;
using PyObject = _object;
using PyTypeObject = _typeobject;
using freefunc = void (*)(void *);
extern "C" PyTypeObject *Py_TYPE(PyObject *);
extern "C" void *PyType_GetSlot(PyTypeObject *, int);
extern "C" void Py_DecRef(PyObject *);

//--- sdk/typeslots.h
#pragma once
#define Py_tp_free 74

//--- sdk/exception
#pragma once
#define _LIBCPP_VERSION 210000
namespace std {
[[noreturn]] void terminate() noexcept;
}

//--- use.cpp
#include <Python.h>
#include <exception>

#define SLOT [[clang::annotate("safe_cxx.cpython.type_slot")]]
#define FREE [[clang::annotate("safe_cxx.cpython.free_instance")]]

class [[clang::annotate("safe_cxx.cpython.module_reference")]] ModuleReference final {
public:
  ModuleReference() = default;
  ModuleReference(const ModuleReference &) = delete;
  ModuleReference &operator=(const ModuleReference &) = delete;
  PyObject *get() const noexcept { return Value; }
  void reset(PyObject *Replacement) noexcept {
    auto *Previous = Value;
    Value = Replacement;
    Py_DecRef(Previous);
  }
private:
  PyObject *Value;
};

struct State {
  ModuleReference slots[2];
};

SLOT freefunc deallocation_slot(PyTypeObject *Type) {
  return reinterpret_cast<freefunc>(PyType_GetSlot(Type, Py_tp_free));
}

FREE void free_instance(PyObject *Object) {
  const auto Free = deallocation_slot(Py_TYPE(Object));
  if (!Free) std::terminate();
  Free(Object);
}

#ifdef INVALID
// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython call or slot adapter
FREE void twice(PyObject *Object) {
  const auto Free = deallocation_slot(Py_TYPE(Object));
  if (!Free) std::terminate();
  Free(Object);
  Free(Object);
}

// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython call or slot adapter
FREE void without_guard(PyObject *Object) {
  const auto Free = deallocation_slot(Py_TYPE(Object));
  Free(Object);
}

void borrowed_object(PyObject *Object) {
  // CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}without a proven ownership transition
  free_instance(Object);
}

void automatic_state_slot() {
  // CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}without a proven input claim
  ModuleReference Local;
}
#endif