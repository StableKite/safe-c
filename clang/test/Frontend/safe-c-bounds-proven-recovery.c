// A compound assignment whose right side was refused has no computation type.
// (The array access is what makes the prover run.)
// RUN: rm -rf %t && split-file %s %t
// RUN: %clang --target=arm64-apple-macosx -fsafe-c -fsafe-c-bounds=proven -ffreestanding -isystem %t/include -fsyntax-only -Xclang -verify -Xclang -verify-ignore-unexpected=note %t/a.c

//--- include/rand.h
long lrand48(void);

//--- a.c
#include <rand.h>
struct s { long n; };
long local(int id) {
  int a[4] = {0};
  long acc = a[1];
  acc += lrand48() + id; // expected-error {{'lrand48' uses one generator the whole program shares}}
  return acc;
}
int field(struct s *p, int id) {
  int a[4] = {0};
  p->n += lrand48() + id; // expected-error {{'lrand48' uses one generator the whole program shares}}
  return a[1];
}
