// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
#include <Python.h>
#include <type_traits>

template <class Callable>
[[clang::annotate("safe_cxx.cpython.public_attached_call")]]
auto attached(Callable &&callable
#if !defined(TEST_UNCHECKED_ATTACHMENT_CALL)
              [[clang::noescape]]
#endif
              ) -> decltype(callable())
    requires (std::is_void_v<decltype(callable())> || std::is_arithmetic_v<decltype(callable())> ||
              std::is_enum_v<decltype(callable())>) {
    class [[clang::annotate("safe_cxx.cpython.thread_attach_scope")]] AttachThread final {
    public:
#if defined(TEST_MISSING_ENSURE)
        AttachThread() noexcept {}
#else
        AttachThread() noexcept : state_(PyGILState_Ensure()) {}
#endif
        AttachThread(const AttachThread &) = delete;
        AttachThread &operator=(const AttachThread &) = delete;
        ~AttachThread() {
#if defined(TEST_FOREIGN_ATTACHMENT_TOKEN)
            PyGILState_Release(PyGILState_LOCKED);
#elif !defined(TEST_MISSING_RELEASE)
            PyGILState_Release(state_);
#endif
        }

    private:
        const PyGILState_STATE state_ = PyGILState_UNLOCKED;
    };
    const AttachThread attach_thread;
    return callable();
}

int nested_attachment(const int &value) {
    return attached([&] { return attached([&] { return value; }); });
}

#if defined(TEST_OPAQUE_ATTACHMENT_CALL)
int opaque();
int invalid_attachment() { return attached(opaque); }
#endif

#if defined(TEST_ESCAPED_ATTACHMENT_CALL)
int callback() { return 1; }
auto escaped_attachment = &attached<decltype(callback) &>;
#endif
