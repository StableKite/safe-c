// RUN: %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DMISSING_ATTACHMENT %s 2>&1 | FileCheck %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DWRONG_RESULT %s 2>&1 | FileCheck %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DSWAPPED_ARGUMENTS %s 2>&1 | FileCheck %s

// CHECK: error: an unproven CPython call or slot adapter

#include "safe-cxx-cpython-copyable-reference.cpp"

[[clang::annotate("safe_cxx.cpython.dictionary_reference")]]
Reference get_owned_item(PyObject *dictionary, PyObject *key) noexcept {
#ifndef MISSING_ATTACHMENT
    (void) PyThreadState_Get();
#endif
    PyObject *value = nullptr;
    PyDict_GetItemRef(dictionary, key, &value);
#ifdef WRONG_RESULT
    return Reference(key);
#else
    return Reference(value);
#endif
}

[[clang::annotate("safe_cxx.cpython.dictionary_reference")]]
Reference owned_default(PyObject *dictionary, PyObject *key, PyObject *fallback) noexcept {
    (void) PyThreadState_Get();
    PyObject *value = nullptr;
#ifdef SWAPPED_ARGUMENTS
    PyDict_SetDefaultRef(dictionary, fallback, key, &value);
#else
    PyDict_SetDefaultRef(dictionary, key, fallback, &value);
#endif
    return Reference(value);
}
