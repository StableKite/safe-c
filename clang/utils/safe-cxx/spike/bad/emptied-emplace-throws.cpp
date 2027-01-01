// expect: dereferencing 'o', which may be null here
#include <cstdio>
#include <optional>
#include <stdexcept>
struct T {
  int a = 0;
  explicit T(int n) : a(n) { if (n < 0) throw std::runtime_error("x"); }
};
int main() {
  std::optional<T> o{std::in_place, 1};
  try { o.emplace(-1); } catch (const std::exception &) {}
  std::printf("%d\n", o->a);
}
