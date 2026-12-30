// '&a == &b' asks whether two names are one object. The comparison uses the
// address up and leaves a bool, so no pointer is left to outlive anything.
// Every other use of '&' on an object is still refused.
// RUN: %clang_cc1 -std=c++20 -fsyntax-only -fsafe-cxx -verify -verify-ignore-unexpected=note %s

struct Point { int x = 0, y = 0; };
struct Base { int b = 0; };
struct Derived : Base { int d = 0; };

const int &larger(const int &a, const int &b) { return a > b ? a : b; }

bool same(const int &a, const int &b) { return &a == &b; }
bool differ(const int &a, const int &b) { return &a != &b; }
bool parens(const int &a, const int &b) { return (&a) == (&b); }
bool constAndNot(const int &a, int &b) { return &a == &b; }
bool fields(const Point &p, const int &n) { return &p.x == &n || &p.y != &n; }
bool bases(const Base &b, const Derived &d) { return &b == &d; }
bool withPointer(const int &a, const int *p) { return &a == p || p != &a; }
bool inLambda(const int &a, const int &b) {
  auto f = [&] { return &a == &b; };
  return f();
}
template <class T> bool sameT(const T &a, const T &b) { return &a == &b; }
bool useT(const Point &p, const Point &q) { return sameT(p, q); }

int whichOne() {
  int a = 7, b = 7;
  const int &r = larger(a, b);
  return &r == &a ? 1 : 2;
}

// The address may not leave the comparison.
int *keep(int &a, int &b) {
  return &a == &b ? &a : &b; // expected-error {{taking the address of an object is not allowed}} expected-error {{taking the address of an object is not allowed}}
}
bool viaLocal(int &a, int &b) {
  int *p = &a; // expected-error {{taking the address of an object is not allowed}}
  return p == &b;
}
bool take(int *p);
bool viaCall(int &a, int &b) {
  return take(&a) == take(&b); // expected-error 2 {{taking the address of an object is not allowed}}
}
bool viaComma(int &a, int &b, int &c) {
  return (&a, &b) == &c; // expected-error 2 {{taking the address of an object is not allowed}} expected-warning {{left operand of comma operator has no effect}}
}
bool viaChoice(bool w, int &a, int &b, int &c) {
  return (w ? &a : &b) == &c; // expected-error 2 {{taking the address of an object is not allowed}}
}
bool viaArithmetic(int &a, int &b) {
  return &a + 1 == &b; // expected-error {{taking the address of an object is not allowed}} expected-error {{pointer arithmetic is not allowed}}
}
bool viaCast(int &a, long n) {
  return reinterpret_cast<long>(&a) == n; // expected-error {{taking the address of an object is not allowed}} expected-error {{reinterpret_cast is not allowed}} expected-error {{the PointerToIntegral conversion is not allowed}}
}

// Which of two objects comes first in memory is unspecified, and no program
// needs it to ask whether they are one object.
bool ordered(const int &a, const int &b) {
  return &a < &b; // expected-error 2 {{taking the address of an object is not allowed}}
}

// A class's own == is a function call: it gets the pointer and could keep it.
struct Other {};
bool operator==(const int *p, const Other &o);
bool viaOperator(const int &a, const Other &k) {
  return &a == k; // expected-error {{taking the address of an object is not allowed}}
}
