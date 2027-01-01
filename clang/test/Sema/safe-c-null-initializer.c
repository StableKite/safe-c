// RUN: %clang_cc1 -fsyntax-only -fsafe-c -fbounds-safety -fnullability-safety \
// RUN:   -fnullability-default=nonnull -include safec.h -verify %s

// Null given to a nonnull member by an initializer is refused like null
// assigned to it.
struct J {
  int k;
};
struct M {
  int a;
  const struct J *_Static o;
  const struct J *_Static _Nullable maybe;
};
struct Outer {
  struct M m;
};
union U {
  const struct J *_Static o;
  int n;
};
static const struct J one = {1};
static const struct J *_Static _Nullable get(int n) {
  if (n < 5)
    return 0;
  return &one;
}
static int use(const struct M *m) { return m->o->k; }

int named(int n) {
  struct M m = {.a = 1, .o = get(n)}; // expected-error {{assigning nullable pointer to nonnull member 'o'}} expected-note {{add a null check}}
  return use(&m);
}
int positional(int n) {
  struct M m = {1, get(n)}; // expected-error {{assigning nullable pointer to nonnull member 'o'}} expected-note {{add a null check}}
  return use(&m);
}
int literal(int n) {
  return use(&(struct M){.a = 1, .o = get(n)}); // expected-error {{assigning nullable pointer to nonnull member 'o'}} expected-note {{add a null check}}
}
int element(int n) {
  struct M m[2] = {{1, get(n)}, {2, &one}}; // expected-error {{assigning nullable pointer to nonnull member 'o'}} expected-note {{add a null check}}
  return use(&m[0]);
}
int nested(int n) {
  struct Outer x = {.m = {.o = get(n)}}; // expected-error {{assigning nullable pointer to nonnull member 'o'}} expected-note {{add a null check}}
  return use(&x.m);
}
int variable(int n) {
  const struct J *_Static _Nullable p = get(n);
  struct M m = {1, p}; // expected-error {{assigning nullable pointer to nonnull member 'o'}} expected-note {{add a null check}}
  return use(&m);
}
int in_union(int n) {
  union U u = {.o = get(n)}; // expected-error {{assigning nullable pointer to nonnull member 'o'}} expected-note {{add a null check}}
  return u.n;
}
int in_array(int n) {
  const struct J *_Static v[2] = {get(n), &one}; // expected-error {{storing nullable pointer into an element of 'this array', which is nonnull}} expected-note {{add a null check}}
  return v[0]->k;
}
struct Array {
  const struct J *_Static v[2];
};
int in_member_array(int n) {
  struct Array a = {{[1] = get(n), [0] = &one}}; // expected-error {{storing nullable pointer into an element of 'this array', which is nonnull}} expected-note {{add a null check}}
  return a.v[1]->k;
}

int checked(int n) {
  const struct J *_Static _Nullable p = get(n);
  if (!p)
    return 0;
  struct M m = {1, p};
  return use(&m);
}
int nullable_member(int n) {
  struct M m = {1, &one, get(n)};
  return m.maybe ? m.maybe->k : use(&m);
}
int nullable_elements(int n) {
  const struct J *_Static _Nullable v[2] = {get(n), &one};
  const struct J *_Static _Nullable p = v[1];
  return p ? p->k : 0;
}
// The usual way to zero a struct before filling it in.
int zeroed(void) {
  struct M m = {0};
  m.o = &one;
  return use(&m);
}
