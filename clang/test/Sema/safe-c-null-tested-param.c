// RUN: %clang_cc1 -fsyntax-only -fsafe-c -fbounds-safety -fnullability-safety \
// RUN:   -fnullability-default=nonnull -include safec.h -verify=expected,both %s
// RUN: %clang_cc1 -fsyntax-only -fsafe-c -fbounds-safety -fnullability-safety \
// RUN:   -fnullability-default=nonnull -include safec.h -verify=nobody,both -DNO_BODY %s

// A parameter that the function tests for null may be given null by callers, so
// every use of it needs the test.
#define NULL ((void *)0)
__attribute__((noreturn)) static void stop(int c) { for (;;) {} }
static void say(void) {}
struct J {
  int k;
  const struct J *_Static _Nullable next;
};

int after_test(const struct J *j) {
  if (!j)
    say();
  return j->k; // both-error {{dereference of nullable pointer}} both-note {{add a null check}}
}
int compared(const struct J *j) {
  int z = j == NULL;
  return j->k + z; // both-error {{dereference of nullable pointer}} both-note {{add a null check}}
}
int before_test(const struct J *j) {
  int k = j->k; // both-error {{dereference of nullable pointer}} both-note {{add a null check}}
  return j ? k : 0;
}
static int give_null(void) { return after_test(NULL); }

int returns_early(const struct J *j) {
  if (!j)
    return 0;
  return j->k;
}
int untested(const struct J *j) { return j->k; }
// This tests the next one, so callers may not pass null.
int walk(const struct J *j) {
  int n = 0;
  for (;;) {
    n += j->k;
    j = j->next;
    if (!j)
      return n;
  }
}
int walk_null(void) { return walk(NULL); } // both-error {{passing nullable pointer to nonnull parameter 'j'}} both-note {{add a null check}}

// A function whose body shows that it never returns is like a _Noreturn one.
#ifdef NO_BODY
void die(void);
#else
static void die(void) {
  say();
  stop(1);
}
#endif
static void spin(void) {
  for (;;) {
  }
}
static void either(int c) {
  if (c)
    stop(1);
  spin();
}
static void maybe(int c) {
  if (c)
    stop(1);
}
int dies(const struct J *j) {
  if (!j)
    die();
  return j->k; // nobody-error {{dereference of nullable pointer}} nobody-note {{add a null check}}
}
int dies_either_way(const struct J *j) {
  if (!j)
    either(2);
  return j->k;
}
int may_die(const struct J *j, int c) {
  if (!j)
    maybe(c);
  return j->k; // both-error {{dereference of nullable pointer}} both-note {{add a null check}}
}
int dies_sometimes(const struct J *j, int c) {
  if (!j && c)
    spin();
  return j->k; // both-error {{dereference of nullable pointer}} both-note {{add a null check}}
}
