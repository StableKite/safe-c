// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#include <Python.h>

#include <mutex>

namespace {

class [[clang::annotate("safe_cxx.cpython.reference")]] Reference final {
public:
    explicit Reference(PyObject *object = nullptr) noexcept : object_(object) {}
    Reference(const Reference &) = delete;
    Reference(Reference &&origin) noexcept : object_(origin.object_) { origin.object_ = nullptr; }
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

[[clang::annotate("safe_cxx.cpython.new_weak_reference")]]
Reference new_weak_reference(PyObject *input) noexcept {
#if !defined(TEST_WEAK_NO_ATTACHMENT)
    (void) PyThreadState_Get();
#endif
#if !defined(TEST_WEAK_UNCHECKED_NULL)
    if (input == nullptr) return Reference(nullptr);
#endif
#if defined(TEST_WEAK_WITH_CALLBACK)
    return Reference(PyWeakref_NewRef(input, input));
#elif defined(TEST_WEAK_WRONG_SOURCE)
    return Reference(PyWeakref_NewRef(Py_None, nullptr));
#elif defined(TEST_WEAK_BORROWED)
    return Reference(input);
#else
    return Reference(PyWeakref_NewRef(input, nullptr));
#endif
}

[[clang::annotate("safe_cxx.cpython.replace_owned_reference")]]
Reference replace_owned_reference(Reference &destination, Reference incoming) noexcept {
    (void) PyThreadState_Get();
    Reference previous(static_cast<Reference &&>(destination));
#if defined(TEST_REPLACE_BORROWED)
    destination.reset(incoming.get());
#else
    destination.reset(incoming.release());
#endif
    return previous;
}

struct Publication {
    Reference owner;
    bool published = false;
};

class RecordClaims {
public:
#if !defined(TEST_MONITOR_UNMARKED)
    [[clang::annotate("safe_cxx.cpython.monitor_result")]]
#endif
    Reference take() {
#if !defined(TEST_MONITOR_UNLOCKED)
        const std::lock_guard guard(mutex_);
#endif
#if defined(TEST_MONITOR_BORROWED)
        return Reference(slot_.get());
#else
        Reference result(static_cast<Reference &&>(slot_));
        return result;
#endif
    }

    [[clang::annotate("safe_cxx.cpython.monitor_result")]]
    Publication empty() {
        const std::lock_guard guard(mutex_);
        return {Reference(), false};
    }

private:
    std::mutex mutex_;
    Reference slot_;
};

} // namespace

Reference probe_new_weak_reference(PyObject *object) {
    return new_weak_reference(object);
}

Reference probe_replacement(Reference &destination, Reference incoming) {
    return replace_owned_reference(destination, static_cast<Reference &&>(incoming));
}

Reference probe_monitor_result(RecordClaims &claims) { return claims.take(); }
Publication probe_monitor_aggregate(RecordClaims &claims) { return claims.empty(); }
