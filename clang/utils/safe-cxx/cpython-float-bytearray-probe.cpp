// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#include <Python.h>

#include <limits>
#include <span>
#include <stdexcept>

class [[clang::annotate("safe_cxx.cpython.reference")]] ByteArrayOwner final {
public:
    explicit ByteArrayOwner(PyObject *object) noexcept : object_(object) {}
    ByteArrayOwner(const ByteArrayOwner &) = delete;
    ByteArrayOwner &operator=(const ByteArrayOwner &) = delete;
    ~ByteArrayOwner() { (Py_XDECREF)(object_); }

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

[[clang::annotate("safe_cxx.cpython.reference_adopt")]]
ByteArrayOwner adopt(PyObject *object) {
    if (object == nullptr) throw std::runtime_error("CPython did not return an owner");
    return ByteArrayOwner(object);
}

[[clang::annotate("safe_cxx.cpython.make_float_bytearray")]]
ByteArrayOwner copy_float_storage(std::span<const float> input) {
#if !defined(TEST_BYTEARRAY_DETACHED)
    (void) PyThreadState_Get();
#endif
    constexpr auto max_count = static_cast<std::size_t>((std::numeric_limits<Py_ssize_t>::max)())
#if !defined(TEST_BYTEARRAY_UNSCALED_LIMIT)
                               / sizeof(float)
#endif
        ;
    const auto count = input.size();
#if defined(TEST_BYTEARRAY_BAD_GUARD)
    if (count > max_count + 1) throw std::length_error("bytearray is too long");
#else
    if (count > max_count) throw std::length_error("bytearray is too long");
#endif
#if defined(TEST_BYTEARRAY_FOREIGN_ALLOCATOR)
    return adopt(PyBytes_FromStringAndSize(
#else
    return adopt(PyByteArray_FromStringAndSize(
#endif
#if defined(TEST_BYTEARRAY_SHIFTED_SOURCE)
        count == 0 ? "" : reinterpret_cast<const char *>(input.data() + 1),
#else
        count == 0 ? "" : reinterpret_cast<const char *>(input.data()),
#endif
#if defined(TEST_BYTEARRAY_WRONG_WIDTH)
        static_cast<Py_ssize_t>(count * sizeof(double))));
#elif defined(TEST_BYTEARRAY_WRONG_COUNT)
        static_cast<Py_ssize_t>((count + 1) * sizeof(float))));
#else
        static_cast<Py_ssize_t>(count * sizeof(float))));
#endif
}
