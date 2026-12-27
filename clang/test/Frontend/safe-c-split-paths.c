// A pointer that means different things on different paths: what follows the
// join is checked once per path, as if it were written in each branch
// (safe-c-lean/SafeC/CoreSplit.lean).
// RUN: %clang -fsafe-c -ffreestanding -fsyntax-only -DOK %s
// RUN: %clang -fsafe-c -ffreestanding -fsyntax-only -Xclang -verify -Xclang -verify-ignore-unexpected=note %s
#include <safec.h>
struct lim { int max; int min; };
int use(const struct lim *l);
void drop(struct lim *_Owned l);
struct lim *_Owned make(void);

#ifdef OK
int ok_fallback(const struct lim *_Nullable arg) {
  struct lim def = {1, 2};
  const struct lim *lim = arg;
  if (!lim) lim = &def;
  return use(lim);
}
int ok_goto(const struct lim *_Nullable a, int n) {
  struct lim def = {1, 2};
  const struct lim *x = a ? a : &def;
  int r = -1;
  struct lim *_Owned o = make();
  if (n) goto out;
  r = use(x);
out:
  drop(o);
  return r;
}
int ok_local_after(struct lim *_Nullable a, int n) {
  struct lim def = {1, 2};
  const struct lim *x = a ? a : &def;
  int r = 0;
  for (int i = 0; i < n; i++) { struct lim in = {i, 4}; const struct lim *z = &in; r += use(z) + use(x); }
  { struct lim *_Owned p = make(); r += use(p); drop(p); }
  return r;
}
int ok_loop(const struct lim *_Nullable a, int n) {
  struct lim def = {1, 2};
  const struct lim *x = a ? a : &def;
  int t = 0;
  for (int i = 0; i < n; i++) { if (i == 3) continue; t += use(x); }
  return t;
}
int ok_param(const struct lim *_Nullable lim) {
  struct lim def = {1, 2};
  if (!lim) lim = &def;
  return use(lim);
}
int ok_switch(int c, const struct lim *a) {
  struct lim def = {1, 2}, big = {3, 4};
  const struct lim *x;
  switch (c) { case 0: x = &def; break; case 1: x = &big; break; default: x = a; }
  return use(x);
}
int ok_ternary(const struct lim *_Nullable arg) {
  struct lim def = {1, 2};
  const struct lim *lim = arg ? arg : &def;
  return use(lim) + lim->max;
}
int ok_two(const struct lim *_Nullable a, const struct lim *_Nullable b) {
  struct lim def = {1, 2}, other = {3, 4};
  const struct lim *x = a ? a : &def;
  const struct lim *y = b ? b : &other;
  return use(x) + use(y);
}
int ok_two_params(struct lim *a, struct lim *b, int c) {
  struct lim *p = c ? a : b;
  p->max = 1;
  return a->max;
}
#else
int bad_freed_one(int c) {
  struct lim *_Owned p = make(); struct lim *_Owned q = make();
  const struct lim *x = c ? p : q; // expected-error {{[SC0001]}}
  drop(p);
  int r = use(x);
  drop(q);
  return r;
}
int bad_goto_back(const struct lim *_Nullable a, int n) {
  struct lim *_Owned p = make();
  const struct lim *x = a ? a : p; // expected-error {{[SC0001]}}
again:
  if (n) { drop(p); p = make(); n--; goto again; }
  int r = use(x);
  drop(p);
  return r;
}
int bad_inner_after(struct lim *_Nullable a, int c) {
  struct lim def = {1, 2};
  const struct lim *x = a ? a : &def; // expected-error {{[SC0046]}}
  const struct lim *y = x;
  if (c) { struct lim in = {3, 4}; y = &in; }
  return use(y);
}
int bad_leak_after(const struct lim *_Nullable a) {
  struct lim def = {1, 2};
  const struct lim *x = a ? a : &def; // expected-error {{[SC0046]}}
  struct lim *_Owned o = make();
  return use(x);
}
int bad_loop_after(struct lim *_Nullable a, int n) {
  struct lim def = {1, 2};
  const struct lim *x = a ? a : &def; // expected-error {{[SC0046]}}
  const struct lim *y = x;
  int r = 0;
  for (int i = 0; i < n; i++) { r += use(y); struct lim in = {i, 4}; y = &in; }
  return r;
}
int bad_loop_free(int n) {
  struct lim def = {1, 2};
  struct lim *_Owned p = make();
  const struct lim *x = &def;
  int t = 0;
  for (int i = 0; i < n; i++) { t += use(x); if (i == 2) { x = p; } if (i == 3) { drop(p); p = make(); } } // expected-error {{[SC0001]}}
  drop(p);
  return t;
}
int bad_loop_free2(const struct lim *_Nullable a, int n) {
  struct lim def = {1, 2};
  struct lim *_Owned p = make();
  const struct lim *x = a ? p : &def; // expected-error {{[SC0046]}}
  int t = 0;
  for (int i = 0; i < n; i++) { t += use(x); drop(p); p = make(); }
  drop(p);
  return t;
}
int bad_owner_after(struct lim *_Nullable a, int c) {
  struct lim def = {1, 2};
  const struct lim *x = a ? a : &def; // expected-error {{[SC0046]}}
  int r = use(x);
  { struct lim *_Owned p = make(); r += use(p); }
  return r;
}
int bad_p_inner(const struct lim *_Nullable a) {
  if (!a) { struct lim def = {1, 2}; a = &def; } // expected-error {{[SC0011]}}
  return use(a);
}
int bad_p_loop(const struct lim *_Nullable a, int n) {
  int t = 0;
  for (int i = 0; i < n; i++) { struct lim def = {i, 2}; if (a) t += use(a); a = &def; } // expected-error {{[SC0011]}}
  return t;
}
struct box { const struct lim *_Owned _Nullable l; };
void bad_p_out(struct box *b, struct lim *a) {
  struct lim def = {1, 2};
  a = &def;
  b->l = a; // expected-error {{[SC0004]}}
}
const struct lim *bad_p_ret(const struct lim *_Nullable a) {
  struct lim def = {1, 2};
  if (!a) a = &def;
  return a; // expected-error {{[SC0001]}}
}
void keep(const struct lim *_Static l);
void bad_p_static(const struct lim *a) {
  struct lim def = {1, 2};
  a = &def;
  keep(a); // expected-error {{[SC0014]}}
}
const struct lim *bad_ret_local(const struct lim *_Nullable a) {
  struct lim def = {1, 2};
  const struct lim *x = a;
  if (!x) x = &def;
  return x; // expected-error {{[SC0001]}}
}
int bad_scope(const struct lim *_Nullable a) {
  const struct lim *x = a;
  if (!x) { struct lim def = {1, 2}; x = &def; } // expected-error {{[SC0011]}}
  return use(x);
}
int bad_switch_free(int c) {
  struct lim def = {1, 2};
  struct lim *_Owned p = make();
  const struct lim *x;
  switch (c) { case 0: x = &def; break; case 1: x = p; break; default: x = &def; }
  if (c == 1) drop(p); else drop(p);
  return use(x); // expected-error {{[SC0001]}}
}
int bad_uaf_after(struct lim *_Nullable a, int c) {
  struct lim def = {1, 2};
  const struct lim *x = a ? a : &def; // expected-error {{[SC0046]}}
  int r = use(x);
  { struct lim *_Owned p = make(); const struct lim *q = p; drop(p); r += use(q); }
  return r;
}
#endif
