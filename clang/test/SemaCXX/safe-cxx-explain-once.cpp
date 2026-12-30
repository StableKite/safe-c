// A function that breaks one rule several times gets the reason and the fix
// with the first refusal only. Each later one is still an error at its own
// place, so nothing is hidden, but it ends at the rule and its code.
// RUN: %clang_cc1 -std=c++20 -fsyntax-only -fsafe-cxx -verify %s

int twice(int a, int b) {
  int *p = &a; // expected-error {{taking the address of an object is not allowed; the checker follows references, not raw pointers}} expected-note {{use a reference}}
  int *q = &b; // expected-error {{taking the address of an object is not allowed [SCX0056]}}
  int *r = &a; // expected-error {{taking the address of an object is not allowed [SCX0056]}}
  return 0;
}

// The next function starts over: its reader may not have seen the one above.
int next(int a) {
  int *p = &a; // expected-error {{taking the address of an object is not allowed; the checker follows references, not raw pointers}} expected-note {{use a reference}}
  return 0;
}

// A different rule in the same function is explained in full.
int other(int a, int *p) {
  int *q = &a; // expected-error {{taking the address of an object is not allowed; the checker follows references, not raw pointers}} expected-note {{use a reference}}
  p = p + 1;   // expected-error {{pointer arithmetic is not allowed; the result can point outside the object}} expected-note {{use std::span, a container or an index}}
  int *r = &a; // expected-error {{taking the address of an object is not allowed [SCX0056]}}
  p = p + 2;   // expected-error {{pointer arithmetic is not allowed [SCX0055]}}
  return 0;
}
