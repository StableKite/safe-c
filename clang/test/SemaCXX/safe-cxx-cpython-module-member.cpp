// RUN: %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DDETACHED %s 2>&1 | FileCheck %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DNO_GUARD %s 2>&1 | FileCheck %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DWRONG_GUARD %s 2>&1 | FileCheck %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DSTEALS %s 2>&1 | FileCheck %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DWRONG_LOAN %s 2>&1 | FileCheck %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DEXTRA_CALL %s 2>&1 | FileCheck %s

// CHECK: error: an unproven CPython call or slot adapter
#include <Python.h>

#if defined(DETACHED) || defined(EXTRA_CALL)
void arbitrary_operation();
#endif

class [[clang::annotate("safe_cxx.cpython.reference")]] Reference final {
public:
    explicit Reference(PyObject *object = nullptr) noexcept : object_(object) {}
    Reference(const Reference &) = delete;
    Reference &operator=(const Reference &) = delete;
    ~Reference() { (Py_XDECREF)(object_); }

    PyObject *get() const noexcept { return object_; }
    PyObject *release() noexcept {
        auto *object = object_;
        object_ = nullptr;
        return object;
    }
    void reset(PyObject *object) noexcept {
        auto *previous = object_;
        object_ = object;
        (Py_XDECREF)(previous);
    }

private:
    PyObject *object_ = nullptr;
};

[[clang::annotate("safe_cxx.cpython.module_member")]]
int publish(PyObject *module, const Reference &value) {
#if defined(DETACHED)
    arbitrary_operation();
#else
    (void) PyThreadState_Get();
#endif
#if defined(WRONG_GUARD)
    if (module != nullptr) return -1;
#elif !defined(NO_GUARD)
    if (module == nullptr) return -1;
#endif
#if defined(STEALS)
    return PyModule_AddObject(module, "answer", value.get());
#elif defined(WRONG_LOAN)
    return PyModule_AddObjectRef(module, "answer", module);
#elif defined(EXTRA_CALL)
    arbitrary_operation();
    return PyModule_AddObjectRef(module, "answer", value.get());
#else
    return PyModule_AddObjectRef(module, "answer", value.get());
#endif
}

int register_member(PyObject *module, const Reference &value) {
    return publish(module, value);
}
