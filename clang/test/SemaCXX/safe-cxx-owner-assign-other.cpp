// A library container assigned through an operator= of its own that is not
// the copy or move one (s = "text", s = 7) may free its buffer, so it ends the
// references into the old value like any other non-const call. It did not
// when the container had been built from an argument.
// RUN: rm -rf %t && split-file %s %t
// RUN: %clang_cc1 -std=c++20 -fsyntax-only -fsafe-cxx -isystem %t/sys -verify %t/use.cpp

//--- sys/lib.h
#pragma once
namespace lib {
struct [[gsl::Owner]] str {
  str() {}
  template <unsigned long N> str(const char (&t)[N]) { set(t, N); }
  str(const str &o) { set(o.p_, o.n_); }
  ~str() { delete[] p_; }
  str &operator=(const str &o) { set(o.p_, o.n_); return *this; }
  template <unsigned long N> str &operator=(const char (&t)[N]) { set(t, N); return *this; }
  str &operator=(int) { set("", 1); return *this; }
  const char &at(unsigned long i) const [[clang::lifetimebound]] { if (i >= n_) __builtin_trap(); return p_[i]; }
private:
  void set(const char *t, unsigned long n) { char *q = new char[n]; for (unsigned long i = 0; i < n; ++i) q[i] = t[i]; delete[] p_; p_ = q; n_ = n; }
  char *p_ = nullptr;
  unsigned long n_ = 0;
};
}

//--- use.cpp
#include <lib.h>

char from_int() {
  lib::str s("hello");
  const char &c = s.at(0); // expected-error {{'c' points into 's', which a later call may move or free before 'c' is used}}
  s = 7;                   // expected-note {{this call may move or free what 's' holds}}
  return c;                // expected-note {{'c' is used here}}
}

char from_literal() {
  lib::str s = "hello";
  const char &c = s.at(0); // expected-error {{'c' points into 's', which a later call may move or free before 'c' is used}}
  s = "a longer string";   // expected-note {{this call may move or free what 's' holds}}
  return c;                // expected-note {{'c' is used here}}
}

char from_copy() {
  lib::str s("hello"), t("x");
  const char &c = s.at(0); // expected-error {{'c' points into 's', which a later call may move or free before 'c' is used}}
  s = t;                   // expected-note {{this call may move or free what 's' holds}}
  return c;                // expected-note {{'c' is used here}}
}

char default_built() {
  lib::str s;
  s = "hello";
  const char &c = s.at(0); // expected-error {{'c' points into 's', which a later call may move or free before 'c' is used}}
  s = 7;                   // expected-note {{this call may move or free what 's' holds}}
  return c;                // expected-note {{'c' is used here}}
}

char fine() {
  lib::str s("hello");
  s = 7;
  s = "again";
  const char &c = s.at(0);
  return c;
}
