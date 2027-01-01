// RUN: %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DNO_RETAIN %s 2>&1 | FileCheck %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DALIAS_MOVE %s 2>&1 | FileCheck %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DLEAK_ASSIGN %s 2>&1 | FileCheck %s
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DBORROW_ESCAPE %s 2>&1 | FileCheck %s --check-prefix=ESCAPE
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DNO_BORROW_RETAIN %s 2>&1 | FileCheck %s --check-prefix=ADAPTER
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DRELEASE_WITHOUT_TRANSFER %s 2>&1 | FileCheck %s --check-prefix=ADAPTER
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DDISCARD_RELEASE %s 2>&1 | FileCheck %s --check-prefix=TRANSFER
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DADOPT_LOAN %s 2>&1 | FileCheck %s --check-prefix=TRANSFER
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DADOPT_CALLBACK %s 2>&1 | FileCheck %s --check-prefix=TRANSFER
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DTEMPLATE_ADOPT_WITHOUT_STATE %s 2>&1 | FileCheck %s --check-prefix=TRANSFER
// RUN: not %clang_cc1 -std=c++20 -fsafe-cxx -fsyntax-only -isystem %S/Inputs/safe-cxx-cpython -DCARRIER_NO_TRANSFER %s 2>&1 | FileCheck %s --check-prefix=ASSIGNMENT

// CHECK: error: an unproven CPython reference owner operation
// ESCAPE: stack memory associated with local variable
// ADAPTER: error: an unproven CPython call or slot adapter
// TRANSFER: error: a CPython reference call without a proven ownership transition
// ASSIGNMENT: hand-written copy or move assignment

#include <Python.h>

class [[clang::annotate("safe_cxx.cpython.copyable_reference")]] Reference final {
public:
    explicit Reference(PyObject *object = nullptr) noexcept : object_(object) {}

    Reference(const Reference &other) noexcept {
        if (other.object_ == nullptr) return;
        (void) PyThreadState_Get();
#ifdef NO_RETAIN
        object_ = other.object_;
#else
        object_ = (Py_NewRef)(other.object_);
#endif
    }

    Reference(Reference &&other) noexcept : object_(other.object_) {
#ifdef ALIAS_MOVE
        object_ = nullptr;
#else
        other.object_ = nullptr;
#endif
    }

    Reference &operator=(Reference other) noexcept [[clang::lifetimebound]] {
        auto *previous = object_;
        object_ = other.object_;
#ifdef LEAK_ASSIGN
        other.object_ = nullptr;
#else
        other.object_ = previous;
#endif
        return *this;
    }

    ~Reference() { (Py_XDECREF)(object_); }

    PyObject *get() const noexcept [[clang::lifetimebound]] { return object_; }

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

struct Consumer {
    Reference owner{};

    explicit Consumer(const Reference &value) : owner(value) {}

    Consumer(Consumer &&) = default;
    Consumer &operator=(Consumer &&) = default;

    Reference copy() const { return owner; }
    void set(const Reference &next) { owner = next; }
    PyObject *peek() const [[clang::lifetimebound]] { return owner.get(); }
};

struct UnexpectedNull {};

[[clang::annotate("safe_cxx.cpython.reference_borrow")]]
Reference owned_copy(PyObject *object) {
    if (object == nullptr) throw UnexpectedNull();
    (void) PyThreadState_Get();
#ifdef NO_BORROW_RETAIN
    return Reference(object);
#else
    return Reference((Py_NewRef)(object));
#endif
}

struct Transfer {
    Reference value{};

    [[clang::annotate("safe_cxx.cpython.reference_release")]]
    PyObject *release() {
#ifdef RELEASE_WITHOUT_TRANSFER
        return value.get();
#else
        return value.release();
#endif
    }
};

#ifdef DISCARD_RELEASE
void leak(Transfer &value) { value.release(); }
#endif

[[clang::annotate("safe_cxx.cpython.reference_adopt")]]
Reference take(PyObject *object) {
    if (object == nullptr) throw UnexpectedNull();
    return Reference(object);
}

Reference from_number(long number) {
    (void) PyThreadState_Get();
    return take(PyLong_FromLong(number));
}

Reference from_signed(long long value) {
    (void) PyThreadState_Get();
    return take(PyLong_FromLongLong(value));
}

Reference from_unsigned(unsigned long long value) {
    (void) PyThreadState_Get();
    return take(PyLong_FromUnsignedLongLong(value));
}

Reference from_boolean(bool value) {
    (void) PyThreadState_Get();
    return take(PyBool_FromLong(value));
}

Reference from_float(double value) {
    (void) PyThreadState_Get();
    return take(PyFloat_FromDouble(value));
}

#ifdef ADOPT_CALLBACK
double get_number();
Reference from_callback() {
    (void) PyThreadState_Get();
    return take(PyFloat_FromDouble(get_number()));
}
#endif

template <int Tag> class TemplateClaimCarrier {
    explicit TemplateClaimCarrier(Reference value) : value_(static_cast<Reference &&>(value)) {}
    Reference value_;

public:
    [[clang::annotate("safe_cxx.cpython.reference_adopt")]]
    static TemplateClaimCarrier adopt(PyObject *object) {
        return TemplateClaimCarrier(take(object));
    }
};

TemplateClaimCarrier<0> from_implicit_template(double value) {
#ifndef TEMPLATE_ADOPT_WITHOUT_STATE
    (void) PyThreadState_Get();
#endif
    return TemplateClaimCarrier<0>::adopt(PyFloat_FromDouble(value));
}

class ClaimCarrier {
    explicit ClaimCarrier(Reference value) : value_(static_cast<Reference &&>(value)) {}
    Reference value_;

public:
    ClaimCarrier(const ClaimCarrier &) = default;
    ClaimCarrier(ClaimCarrier &&) = default;
    ~ClaimCarrier() = default;

    [[clang::annotate("safe_cxx.cpython.reference_assignment")]]
    ClaimCarrier &operator=(ClaimCarrier other) [[clang::lifetimebound]] {
#ifdef CARRIER_NO_TRANSFER
        value_ = static_cast<Reference &&>(value_);
#else
        value_ = static_cast<Reference &&>(other.value_);
#endif
        return *this;
    }

    [[clang::annotate("safe_cxx.cpython.reference_adopt")]]
    static ClaimCarrier adopt(PyObject *object) { return ClaimCarrier(take(object)); }
};

ClaimCarrier carrier_from_number(long number) {
    (void) PyThreadState_Get();
    return ClaimCarrier::adopt(PyLong_FromLong(number));
}

#ifdef ADOPT_LOAN
Reference invalid_adoption(PyObject *object) { return take(object); }
#endif

#ifdef BORROW_ESCAPE
PyObject *escaped_loan() {
    Reference value;
    return value.get();
}
#endif
