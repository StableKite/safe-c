// expect: dereferencing 's.o', which may be null here
#include <array>
#include <cstdio>
#include <optional>
#include <span>
struct S { std::optional<int> o; };
void g(const std::span<S> &x) { x[0].o.reset(); }
int main() {
  std::array<S, 1> a{S{1}};
  std::span<S> sp = a;
  auto &s = a[0];
  if (s.o) {
    g(sp);
    std::printf("%d\n", *s.o);
  }
}
