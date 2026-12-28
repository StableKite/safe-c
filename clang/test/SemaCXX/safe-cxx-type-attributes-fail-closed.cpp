// Safe C++ refuses a type attribute it has no rule for, wherever it is
// written, once: a calling convention, an address space, a vector type or
// 'noderef' changes how a pointer or a call is compiled and no rule looks at it.
// RUN: %clang_cc1 -triple x86_64-linux-gnu -std=c++20 -fsyntax-only -fsafe-cxx -verify %s

int *__attribute__((address_space(1))) a(int n); // expected-error {{no rules for the attribute 'address_space'}}
__attribute__((noderef)) int *b(int n);          // expected-error {{no rules for the attribute 'noderef'}}
__attribute__((ms_abi)) int c(int n);            // expected-error {{no rules for the attribute 'ms_abi'}}
__attribute__((regparm(1))) int d(int n);        // expected-error {{no rules for the attribute 'regparm'}}
int e(__attribute__((address_space(1))) int *p); // expected-error {{no rules for the attribute 'address_space'}}
typedef int v4 __attribute__((vector_size(16))); // expected-error {{no rules for the attribute 'vector_size'}}
struct __attribute__((address_space(1))) S {     // expected-error {{no rules for the attribute 'address_space'}}
  int x = 0;
};

// Type attributes with a rule.
int *_Nonnull f(int *_Nullable p);
__attribute__((nothrow)) int g(int n);
[[noreturn]] void h();
struct V {
  int x = 0;
  const int &get() const [[clang::lifetimebound]] { return x; }
};
