// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#include "cpython-sdk-probe.cpp"
#include <cstdint>

#if defined(TEST_REVERSE_ADDRESS)
[[clang::annotate("safe_cxx.cpython.native_record_address")]]
const void *record_address(std::uintptr_t address) noexcept {
    return reinterpret_cast<const void *>(address);
}
#else
#if defined(TEST_FOREIGN_ADDRESS)
static const void *other = nullptr;
#endif
#if defined(TEST_SIGNED_ADDRESS)
using Address = std::intptr_t;
#else
using Address = std::uintptr_t;
#endif
#if !defined(TEST_UNMARKED_ADDRESS)
[[clang::annotate("safe_cxx.cpython.native_record_address")]]
#endif
Address record_address(const void *address) noexcept {
#if defined(TEST_EXTRA_ADDRESS_OPERATION)
    static_cast<void>(address);
#endif
#if defined(TEST_FOREIGN_ADDRESS)
    return reinterpret_cast<Address>(other);
#else
    return reinterpret_cast<Address>(address);
#endif
}
#endif

[[clang::annotate("safe_cxx.cpython.weak_reference_target")]]
Owner weak_target(const Owner &weak) noexcept {
#if !defined(TEST_MISSING_WEAK_ATTACHMENT)
    (void) PyThreadState_Get();
#endif
#if PY_VERSION_HEX >= 0x030D0000
    PyObject *object = nullptr;
#if defined(TEST_WRONG_WEAK_OUTPUT)
    PyObject *other_output = nullptr;
    if (PyWeakref_GetRef(weak.get(), &other_output) != 1) return Owner(nullptr);
#elif defined(TEST_WRONG_WEAK_STATUS)
    if (PyWeakref_GetRef(weak.get(), &object) != 0) return Owner(nullptr);
#elif defined(TEST_FOREIGN_WEAK_RECEIVER)
    if (PyWeakref_GetRef(nullptr, &object) != 1) return Owner(nullptr);
#else
    if (PyWeakref_GetRef(weak.get(), &object) != 1) return Owner(nullptr);
#endif
    return Owner(object);
#else
#if defined(TEST_FOREIGN_WEAK_RECEIVER)
    auto *object = PyWeakref_GetObject(nullptr);
#else
    auto *object = PyWeakref_GetObject(weak.get());
#endif
    if (object == nullptr) return Owner(nullptr);
    if ((Py_IsNone)(object)) return Owner(nullptr);
#if defined(TEST_BORROWED_WEAK_TARGET)
    return Owner(object);
#else
    return Owner((Py_NewRef)(object));
#endif
#endif
}

Owner retain_target(const Owner &weak) {
    return weak_target(weak);
}
