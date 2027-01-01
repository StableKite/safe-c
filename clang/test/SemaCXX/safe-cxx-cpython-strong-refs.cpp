// RUN: %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DINVALID=1 %s 2>&1 | FileCheck %s

#include <Python.h>

// Each strong claim keeps the referent alive independently.
void balanced(long value) {
  (void)PyThreadState_Get();
  PyObject *const first = PyLong_FromLong(value);
  PyObject *const second = Py_XNewRef(first);
  Py_DecRef(first);
  PyObject *const third = Py_XNewRef(second);
  Py_DecRef(second);
  Py_DecRef(third);
}

#ifdef INVALID
// CHECK: [[@LINE+3]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void double_release() {
  // There is no claim left for the second decrement.
  (void)PyThreadState_Get();
  PyObject *const object = PyLong_FromLong(42);
  Py_DecRef(object);
  Py_DecRef(object);
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void retain_after_release() {
  (void)PyThreadState_Get();
  PyObject *const object = PyLong_FromLong(42);
  Py_DecRef(object);
  PyObject *const next = Py_XNewRef(object);
  Py_DecRef(next);
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void raw_alias() {
  (void)PyThreadState_Get();
  PyObject *const object = PyLong_FromLong(42);
  PyObject *const alias = object;
  Py_DecRef(alias);
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void unconsumed_claim() {
  (void)PyThreadState_Get();
  PyObject *const object = PyLong_FromLong(42);
  PyObject *const next = Py_XNewRef(object);
  Py_DecRef(next);
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void release_on_one_path(bool exit) {
  (void)PyThreadState_Get();
  PyObject *const object = PyLong_FromLong(42);
  if (exit)
    return;
  Py_DecRef(object);
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void release_of_unowned_input(PyObject *object) {
  (void)PyThreadState_Get();
  Py_DecRef(object);
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyLong_FromLong{{.*}}[SCX0028]
void missing_attachment_check() {
  PyObject *const object = PyLong_FromLong(42);
  Py_DecRef(object);
}
#endif
