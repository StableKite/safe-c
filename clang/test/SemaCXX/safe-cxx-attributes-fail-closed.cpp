// Safe C++ refuses an attribute it has no rule for, as Safe C does: an
// attribute can change what the optimizer assumes or how a function is called,
// and a new one from upstream Clang must not be accepted by default.
// RUN: %clang_cc1 -triple arm64-apple-macos14 -std=c++20 -fsafe-cxx -fsyntax-only -verify %s
struct [[clang::trivial_abi]] Moved { int x = 0; }; // expected-error {{no rules for the attribute 'trivial_abi'}}
__attribute__((optnone)) int slow(int n) { return n; } // expected-error {{no rules for the attribute 'optnone'}}
__attribute__((returns_twice)) int twice(); // expected-error {{no rules for the attribute 'returns_twice'}}
__attribute__((disable_sanitizer_instrumentation)) int bare(int n); // expected-error {{no rules for the attribute 'disable_sanitizer_instrumentation'}}
__attribute__((nothrow)) int quiet(int n);
int undef(__attribute__((maybe_undef)) int n); // expected-error {{no rules for the attribute 'maybe_undef'}}

// Listed: standard attributes and Safe C++'s own annotations.
[[nodiscard]] int result();
[[noreturn]] void stop();
struct Empty {};
struct Holder { [[no_unique_address]] Empty e; int x = 0; };
