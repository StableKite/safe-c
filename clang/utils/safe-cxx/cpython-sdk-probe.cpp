// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#include <Python.h>
#include <string_view>

class [[clang::annotate("safe_cxx.cpython.reference")]] Owner final {
public:
    explicit Owner(PyObject *object) noexcept : object_(object) {}
    Owner(const Owner &) = delete;
    Owner &operator=(const Owner &) = delete;
    ~Owner() { (Py_XDECREF)(object_); }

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

[[clang::annotate("safe_cxx.cpython.encode_unicode")]]
Owner encode_unicode(PyObject *input) noexcept {
    (void) PyThreadState_Get();
    if (input == nullptr) return Owner(nullptr);
#ifdef TEST_WRONG_CODEC
    return Owner(PyUnicode_AsEncodedString(input, "utf-16-le", "ignore"));
#else
    return Owner(PyUnicode_AsEncodedString(input, "utf-16-le", "surrogatepass"));
#endif
}

[[clang::annotate("safe_cxx.cpython.bytes_view")]]
std::string_view view_bytes(const Owner &owner [[clang::lifetimebound]]) noexcept {
    (void) PyThreadState_Get();
    auto *const object = owner.get();
    if (object == nullptr) return {};
    char *data = nullptr;
    Py_ssize_t size = 0;
    int status = -1;
#if defined(Py_GIL_DISABLED)
    {
        PyCriticalSection lock{};
        PyCriticalSection_Begin(&lock, object);
        status = PyBytes_AsStringAndSize(object, &data, &size);
        PyCriticalSection_End(&lock);
    }
#elif defined(Py_BEGIN_CRITICAL_SECTION)
    Py_BEGIN_CRITICAL_SECTION(object);
    status = PyBytes_AsStringAndSize(object, &data, &size);
    Py_END_CRITICAL_SECTION()
#else
    static_assert(PY_MAJOR_VERSION == 3 && PY_MINOR_VERSION < 13);
    status = PyBytes_AsStringAndSize(object, &data, &size);
#endif
    if (status < 0) return {};
    if (data == nullptr) return {};
    if (size < 0) return {};
#ifdef TEST_WRONG_LENGTH
    return std::string_view(data, static_cast<std::size_t>(status));
#else
    return std::string_view(data, static_cast<std::size_t>(size));
#endif
}

std::size_t encoded_size(PyObject *input) {
    const Owner bytes = encode_unicode(input);
    return view_bytes(bytes).size();
}

#ifdef TEST_ESCAPE
std::string_view invalid_view(PyObject *input) {
    const Owner bytes = encode_unicode(input);
    return view_bytes(bytes);
}
#endif
