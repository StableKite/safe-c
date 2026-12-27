// RUN: %clang_cc1 -fsafe-c -fbounds-safety -fsyntax-only -verify %s

// Outside __unsafe the count can't be written through a raw pointer.
struct flex {
  unsigned n;
  int data[] __attribute__((__counted_by__(n)));
};
void f(struct flex *p, unsigned k) {
  *__builtin_counted_by_ref(p->data) = k; // expected-error {{'__builtin_counted_by_ref' is a compiler builtin that accesses memory without any check}}
}
