// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#include <Python.h>
#include <string>
#include <string_view>

class [[clang::annotate("safe_cxx.cpython.reference")]] Owner final {
public:
    explicit Owner(PyObject *object = nullptr) noexcept : value_(object) {}
    Owner(const Owner &) = delete;
    Owner &operator=(const Owner &) = delete;
    ~Owner() { (Py_XDECREF)(value_); }

    PyObject *get() const noexcept { return value_; }
    PyObject *release() noexcept {
        auto *value = value_;
        value_ = nullptr;
        return value;
    }
    void reset(PyObject *value) noexcept {
        auto *previous = value_;
        value_ = value;
        (Py_XDECREF)(previous);
    }

private:
    PyObject *value_ = nullptr;
};

[[clang::annotate("safe_cxx.cpython.retain_module_name")]]
Owner module_name(PyObject *module) noexcept {
    (void) PyThreadState_Get();
    if (module == nullptr) return Owner(nullptr);
#if defined(TEST_FILENAME_INSTEAD)
    return Owner(PyModule_GetFilenameObject(module));
#else
    return Owner(PyModule_GetNameObject(module));
#endif
}

[[clang::annotate("safe_cxx.cpython.publish_named_member")]]
int set_module_alias(PyObject *module, const std::string &name, const Owner &value) {
    (void) PyThreadState_Get();
    if (module == nullptr) return -1;
#if defined(TEST_SHIFTED_ALIAS)
    return PyModule_AddObjectRef(module, name.c_str() + 1, value.get());
#else
    return PyModule_AddObjectRef(module, name.c_str(), value.get());
#endif
}

[[clang::annotate("safe_cxx.cpython.error_indicator")]]
PyObject *allocation_error() noexcept {
    (void) PyThreadState_Get();
    (void) PyErr_NoMemory();
    return nullptr;
}

[[clang::annotate("safe_cxx.cpython.write_filesystem_utf8")]]
PyObject *decode_filesystem_utf8(std::string_view input) {
    (void) PyThreadState_Get();
    constexpr auto maximum = static_cast<std::size_t>(PY_SSIZE_T_MAX);
    const auto size = input.size();
    if (size > maximum) return allocation_error();
#if defined(TEST_WRONG_UTF8_MODE)
    return PyUnicode_DecodeUTF8(size == 0 ? "" : input.data(), static_cast<Py_ssize_t>(size), "replace");
#else
    return PyUnicode_DecodeUTF8(size == 0 ? "" : input.data(), static_cast<Py_ssize_t>(size), "surrogateescape");
#endif
}
