// expect: dereferencing 's.o', which may be null here
#include <cstdio>
#include <optional>
struct S { std::optional<int> o; };
struct W {
  S &s;
  explicit W(S &x) : s(x) {}
  void clear() const { s.o.reset(); }
};
int main() {
  S s{1};
  W w(s);
  if (s.o) {
    w.clear();
    std::printf("%d\n", *s.o);
  }
}
