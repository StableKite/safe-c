#include <Python.h>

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

[[clang::annotate("safe_cxx.cpython.static_table")]] extern PyModuleDef skbind_module;

[[clang::annotate("safe_cxx.cpython.is_type_reference")]]
bool is_type_reference(const Reference &owner) noexcept {
    (void) PyThreadState_Get();
    auto *const object = owner.get();
    if (object == nullptr) return false;
    return (PyType_Check)(object) != 0;
}

[[clang::annotate("safe_cxx.cpython.type_module_reference")]]
Reference retain_type_module(PyTypeObject *type) noexcept {
    (void) PyThreadState_Get();
    if (type == nullptr) return Reference(nullptr);
    return Reference((Py_XNewRef)(PyType_GetModule(type)));
}

[[clang::annotate("safe_cxx.cpython.error_indicator")]]
void clear_error() noexcept {
    (void) PyThreadState_Get();
    PyErr_Clear();
}

[[clang::annotate("safe_cxx.cpython.registered_base_module")]]
Reference retain_registered_base_module(const Reference &base) noexcept {
#ifndef TEST_BASE_MODULE_NO_ATTACHMENT
    (void) PyThreadState_Get();
#endif
#ifdef TEST_BASE_MODULE_UNCHECKED_TYPE
    if (false) return Reference(nullptr);
#else
    if (!is_type_reference(base)) return Reference(nullptr);
#endif
    Reference module = retain_type_module(reinterpret_cast<PyTypeObject *>(base.get()));
    if (module.get() == nullptr) {
        clear_error();
        return Reference(nullptr);
    }
#ifdef TEST_BASE_MODULE_WRONG_DEFINITION
    if (PyModule_GetDef(module.get()) != static_cast<PyModuleDef *>(nullptr)) return Reference(nullptr);
#else
    if (PyModule_GetDef(module.get()) != &skbind_module) return Reference(nullptr);
#endif
    return module;
}

[[clang::annotate("safe_cxx.cpython.static_table")]]
PyModuleDef skbind_module = {PyModuleDef_HEAD_INIT, "root_fixture", nullptr, 0,
                            nullptr, nullptr, nullptr, nullptr, nullptr};

} // namespace

Reference probe_registered_base_module(const Reference &base) {
    return retain_registered_base_module(base);
}
