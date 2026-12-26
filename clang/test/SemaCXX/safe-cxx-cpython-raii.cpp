// RUN: rm -rf %t && split-file %s %t
// RUN: %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -isystem %t/sys %t/use.cpp
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -isystem %t/sys -DINVALID=1 %t/use.cpp 2>&1 | FileCheck %t/use.cpp

//--- sys/memory
#define _LIBCPP_VERSION 210000
namespace std {
template <class T, T Value> struct integral_constant {
  constexpr operator T() const noexcept { return Value; }
};
template <class T, class D> class unique_ptr {
  T *Pointer;

public:
  explicit unique_ptr(T *Pointer) noexcept : Pointer(Pointer) {}
  unique_ptr(const unique_ptr &) = delete;
  unique_ptr &operator=(const unique_ptr &) = delete;
  ~unique_ptr() {
    if (Pointer)
      D{}(Pointer);
  }
  T *get() const noexcept { return Pointer; }
  T *release() noexcept {
    T *Old = Pointer;
    Pointer = nullptr;
    return Old;
  }
  void reset(T *Value = nullptr) noexcept {
    T *Old = Pointer;
    Pointer = Value;
    if (Old)
      D{}(Old);
  }
};
} // namespace std

//--- use.cpp
#include <Python.h>
#include <memory>

using Decrement = std::integral_constant<decltype(&Py_DecRef), &Py_DecRef>;
using Reference = std::unique_ptr<PyObject, Decrement>;

void independent_references(long value) {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(value));
  Reference second(Py_XNewRef(first.get()));
  first.reset();
  second.reset(Py_XNewRef(second.get()));
}

void transfer_a_reference(long value) {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(value));
  Reference second(first.release());
  Py_DecRef(second.release());
}

void checked_nonnull_retain(long value) {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(value));
  if (first.get() == nullptr)
    return;
  Reference second(Py_NewRef(first.get()));
}

void preserve_a_live_borrow(long value) {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(value));
  PyObject *const borrowed = first.get();
  if (borrowed == nullptr)
    return;
  Reference second(Py_NewRef(borrowed));
  first.reset();
  Reference third(Py_XNewRef(second.get()));
}

#ifdef INVALID
// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void adopt_borrow() {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(1024));
  Reference second(first.get());
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void decrement_borrow() {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(1024));
  Py_DecRef(first.get());
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void retain_after_reset() {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(1024));
  first.reset();
  Reference second(Py_XNewRef(first.get()));
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void untracked_release() {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(1024));
  first.release();
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void release_twice() {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(1024));
  Py_DecRef(first.release());
  Py_DecRef(first.release());
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void unchecked_nonnull_retain() {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(1024));
  Reference second(Py_NewRef(first.get()));
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void keep_a_borrow_after_reset() {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(1024));
  PyObject *const borrowed = first.get();
  first.reset(PyLong_FromLong(2048));
  Reference second(Py_XNewRef(borrowed));
}

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void consume_a_borrow_variable() {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(1024));
  PyObject *const borrowed = first.get();
  Py_DecRef(borrowed);
}

decltype(nullptr) call_with_side_effects();

// CHECK: [[@LINE+2]]:{{[0-9]+}}: error: {{.*}}PyThreadState_Get{{.*}}[SCX0028]
void extra_call_while_owned() {
  (void)PyThreadState_Get();
  Reference first(PyLong_FromLong(1024));
  first.reset(call_with_side_effects());
}
#endif
