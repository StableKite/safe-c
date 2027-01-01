// RUN: %clang_cc1 -std=c++20 -fsafe-cxx -fsafe-c-bounds=proven -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsafe-c-bounds=proven -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DINVALID=1 -ferror-limit=0 %s 2>&1 | FileCheck %s

#include <Python.h>

#define OWNED_RETURN [[clang::annotate("safe_cxx.cpython.owned_return")]]

class [[clang::annotate("safe_cxx.cpython.reference")]] Reference final {
public:
  explicit Reference(PyObject *Object = nullptr) noexcept : Object(Object) {}
  Reference(const Reference &) = delete;
  Reference &operator=(const Reference &) = delete;
  ~Reference() { Py_DecRef(Object); }

  PyObject *get() const noexcept { return Object; }
  PyObject *release() noexcept {
    auto *Previous = Object;
    Object = nullptr;
    return Previous;
  }
  void reset(PyObject *Replacement) noexcept {
    auto *Previous = Object;
    Object = Replacement;
    Py_DecRef(Previous);
  }

private:
  PyObject *Object = nullptr;
};

extern "C" OWNED_RETURN PyObject *make_object(PyObject *, PyObject *) {
  (void)PyThreadState_Get();
  Reference Original(PyLong_FromLong(1024));
  if (Original.get() == nullptr)
    return nullptr;
  Reference Result(Py_NewRef(Original.get()));
  Original.reset(Py_XNewRef(Original.get()));
  Original.reset(nullptr);
  return Result.release();
}

bool compares_presence(const Reference &Owner) {
  return Owner.get() != nullptr && nullptr != Owner.get();
}

bool as_condition(const Reference &Owner) {
  if (Owner.get())
    return true;
  return !Owner.get();
}

#ifdef INVALID
PyObject *escapes_from_check(const Reference &Owner) {
  // CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}without a proven ownership transition
  return Owner.get() ? Owner.get() : nullptr;
}
// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython owned return
extern "C" OWNED_RETURN PyObject *borrowed_result(PyObject *, PyObject *Borrowed) {
  return Borrowed;
}

extern "C" OWNED_RETURN PyObject *local_borrowed_result() {
  (void)PyThreadState_Get();
  Reference Owner(PyLong_FromLong(1024));
  // CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}[SCX0215]
  return Owner.get();
}

void unproven_adoption(PyObject *Input) {
  // CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}without a proven input claim
  Reference Owner(Input);
}

void discarded_call_result() {
  // CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}without a proven ownership transition
  make_object(nullptr, nullptr);
}

// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython owned return
extern "C" OWNED_RETURN PyObject *leak_on_failure() {
  (void)PyThreadState_Get();
  PyObject *const Forgotten = PyLong_FromLong(1024);
  return nullptr;
}

// CHECK: [[@LINE+1]]:{{[0-9]+}}: error: {{.*}}unproven CPython owned return
extern "C" OWNED_RETURN PyObject *transfer_twice() {
  (void)PyThreadState_Get();
  Reference Owner(PyLong_FromLong(1024));
  Py_DecRef(Owner.release());
  return Owner.release();
}
#endif