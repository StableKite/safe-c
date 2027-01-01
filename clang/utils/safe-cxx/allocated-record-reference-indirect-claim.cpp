#include <Python.h>
#define SKBIND_CPYTHON_CALL_CONTRACT(name) [[clang::annotate("safe_cxx.cpython." name)]]
#if defined(__clang__)
#define SKBIND_CPYTHON_REFERENCE [[clang::annotate("safe_cxx.cpython.reference")]]
#else
#define SKBIND_CPYTHON_REFERENCE
#endif
class SKBIND_CPYTHON_REFERENCE Reference final {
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
#undef SKBIND_CPYTHON_REFERENCE
SKBIND_CPYTHON_CALL_CONTRACT("type_slot")
inline allocfunc allocation_slot(PyTypeObject *type) noexcept {
    return reinterpret_cast<allocfunc>(PyType_GetSlot(type, Py_tp_alloc));
}

SKBIND_CPYTHON_CALL_CONTRACT("allocate")
inline PyObject *allocate_instance(PyTypeObject *type) {
    (void) PyThreadState_Get();
    const auto allocate = allocation_slot(type);
    if (!allocate) {
        PyErr_SetString(PyExc_SystemError, "extension type has no allocation slot");
        return nullptr;
    }
    return allocate(type, 0);
}

void allocate_then_drop(PyTypeObject *type) {
    auto *raw = allocate_instance(type);
    const Reference instance(raw);
}
