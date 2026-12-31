// A smart pointer parameter not declared _Nullable holds an object: every call
// proves it, so the function dereferences, stores and returns it unchecked. A
// call to a function nobody can see here must pass an object too, and may empty
// what it is given by non-const reference.

// RUN: %clang_cc1 -std=c++23 -fsyntax-only -fsafe-cxx -isystem %S/Inputs/safe-cxx-smart-ptr -verify -verify-ignore-unexpected=note %s

#include <memory>

struct T {
  int v = 0;
};
using UP = std::unique_ptr<T>;
UP _Nullable find(int key);
UP make();
int use(UP p) { return p->v; }
int look(const std::shared_ptr<T> &p) { return p->v; }
int sink(UP &&p) { return p->v; }
int maybe(UP _Nullable p) { return p ? p->v : 0; }
int fallback(UP p = nullptr) { return p->v; }
struct Holder {
  UP p;
  explicit Holder(UP p) : p(std::move(p)) {}
};
struct Derived : Holder {
  using Holder::Holder;
};
struct Counter {
  int n = 0;
  explicit Counter(UP _Nullable p) : n(p ? 1 : 0) {}
};
struct Methods {
  int m(UP p) { return p->v; }
  static int s(UP p) { return p->v; }
  int operator()(UP p) const { return p->v; }
};
struct StaticCall {
  static int operator()(UP p) { return p->v; }
};
struct Explicit {
  int m(this const Explicit &, UP p) { return p->v; }
};

void refused(bool c) {
  use(nullptr); // expected-error {{passing a smart pointer that may be null to parameter 'p', which is not declared _Nullable is not allowed in Safe C++; check it first, pass std::make_unique(...), or declare the parameter 'std::unique_ptr<T> _Nullable'}}
  use({}); // expected-error {{passing a smart pointer that may be null to parameter}}
  use(find(1)); // expected-error {{passing a smart pointer that may be null to parameter}}
  use(c ? make() : nullptr); // expected-error {{passing a smart pointer that may be null to parameter}}
  UP e;
  use(std::move(e)); // expected-error {{passing a smart pointer that may be null to parameter}}
  std::shared_ptr<T> s;
  look(s); // expected-error {{passing a smart pointer that may be null to parameter}}
  sink(nullptr); // expected-error {{passing a smart pointer that may be null to parameter}}
  fallback(); // expected-error {{passing a smart pointer that may be null to parameter}}
  Methods m;
  m.m(nullptr); // expected-error {{passing a smart pointer that may be null to parameter}}
  Methods::s(nullptr); // expected-error {{passing a smart pointer that may be null to parameter}}
  m(nullptr); // expected-error {{passing a smart pointer that may be null to parameter}}
  StaticCall sc;
  sc(nullptr); // expected-error {{passing a smart pointer that may be null to parameter}}
  Explicit x;
  x.m(nullptr); // expected-error {{passing a smart pointer that may be null to parameter}}
  Holder h(nullptr); // expected-error {{passing a smart pointer that may be null to parameter}}
  void unnamed(UP);
  unnamed(nullptr); // expected-error {{passing a smart pointer that may be null to a parameter which is not declared _Nullable}}
  Derived d(nullptr); // expected-error {{passing a smart pointer that may be null to a parameter}}
  auto f = [](UP p) { return p->v; };
  f(nullptr); // expected-error {{passing a smart pointer that may be null to parameter}}
  auto g = [](auto p) { return p->v; };
  g(find(2)); // expected-error {{passing a smart pointer that may be null to parameter}}
}

// The callee is out of sight.
void unseen(int (*fp)(UP)) {
  fp(nullptr); // expected-error {{passing a smart pointer that may be null to a function that cannot be seen here}}
  auto a = std::make_unique<Holder>(nullptr); // expected-error {{passing a smart pointer that may be null to a function that cannot be seen here}}
  auto b = std::make_shared<Holder>(find(1)); // expected-error {{passing a smart pointer that may be null to a function that cannot be seen here}}
  auto n = std::make_unique<Counter>(nullptr);
}

// The function may empty what it was given, and then has to check it.
int emptied(UP &&p) {
  p.reset();
  return p->v; // expected-error {{dereferencing 'p', which may be null here}}
}
int assigned(UP p) {
  p = nullptr;
  return p->v; // expected-error {{dereferencing 'p', which may be null here}}
}

// A method and the one it overrides agree on what a caller may pass and what
// it may find empty afterwards.
struct Base {
  virtual void keep(UP &p) { p->v = 1; }
  virtual int get(UP _Nullable p) { return p ? 1 : 0; }
  virtual ~Base() = default;
};
struct Weaker : Base {
  void keep(UP _Nullable &p) override { p.reset(); } // expected-error {{_Nullable reference parameter 'p' that is not _Nullable in the method it overrides}}
  int get(UP p) override { return p->v; } // expected-error {{dereferencing _Nullable parameter 'p' without checking it}}
};

UP pass(UP p) { return p; }
UP forward_twice(UP p) { return pass(std::move(p)); }
int accepted(bool c, int (*fp)(UP)) {
  int n = use(make()) + use(std::make_unique<T>()) + maybe(nullptr) +
          maybe(find(1)) + use(c ? make() : std::make_unique<T>());
  if (UP p = find(2))
    n += use(std::move(p));
  UP q = find(3);
  if (!q)
    return n;
  n += sink(static_cast<UP &&>(q));
  auto s = std::make_shared<T>();
  n += look(s) + fp(make());
  Holder h(make());
  auto a = std::make_unique<Holder>(make());
  return n + h.p->v + a->p->v;
}
