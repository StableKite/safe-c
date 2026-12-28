// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#include <Python.h>
#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

#define CPYTHON_PROOF(Name) [[clang::annotate("safe_cxx.cpython." Name)]]

class CPYTHON_PROOF("reference") Claim final {
public:
    explicit Claim(PyObject *object = nullptr) noexcept : object_(object) {}
    Claim(const Claim &) = delete;
    Claim &operator=(const Claim &) = delete;
    ~Claim() { (Py_XDECREF)(object_); }

    PyObject *get() const noexcept { return object_; }

    PyObject *release() noexcept {
        auto *result = object_;
        object_ = nullptr;
        return result;
    }

    void reset(PyObject *object) noexcept {
        auto *previous = object_;
        object_ = object;
        (Py_XDECREF)(previous);
    }

private:
    PyObject *object_ = nullptr;
};

CPYTHON_PROOF("error_indicator")
PyObject *allocation_failure() noexcept {
    (void) PyThreadState_Get();
    (void) PyErr_NoMemory();
    return nullptr;
}

CPYTHON_PROOF("write_filesystem_utf8")
PyObject *decode(std::string_view input) {
    (void) PyThreadState_Get();
    constexpr auto max_length = static_cast<std::size_t>(PY_SSIZE_T_MAX);
    const auto length = input.size();
    if (length > max_length) return allocation_failure();
    return PyUnicode_DecodeUTF8(length == 0 ? "" : input.data(),
                                static_cast<Py_ssize_t>(length), "surrogateescape");
}

#if defined(TEST_UNCHECKED_CALLBACK)
#define CALLBACK_NOESCAPE
#else
#define CALLBACK_NOESCAPE [[clang::noescape]]
#endif

template <class Writer>
CPYTHON_PROOF("write_list")
PyObject *build_list(std::size_t count, Writer &&writer CALLBACK_NOESCAPE) {
    (void) PyThreadState_Get();
    if (count > static_cast<std::size_t>(PY_SSIZE_T_MAX)) return allocation_failure();
    Claim result(PyList_New(static_cast<Py_ssize_t>(count)));
    if (result.get() == nullptr) return nullptr;
#if defined(TEST_UNFILLED_LIST)
    for (std::size_t index = 0; index + 1 < count; ++index) {
#else
    for (std::size_t index = 0; index < count; ++index) {
#endif
        Claim item = writer(index);
        if (item.get() == nullptr) return nullptr;
        if (PyList_SetItem(result.get(), static_cast<Py_ssize_t>(index), item.release()) < 0) return nullptr;
    }
    return result.release();
}

PyObject *decode_many(const std::vector<std::string> &inputs) {
    return build_list(inputs.size(), [&inputs](std::size_t index) {
        return Claim(decode(inputs.at(index)));
    });
}

#if defined(TEST_BORROWED_CLAIM)
void borrow_item_as_owned(PyObject *list) {
    Claim incorrectly_owned(PyList_GetItem(list, 0));
}
#endif
