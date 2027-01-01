// expect: dereferencing 'a.o', which may be null here
#include <algorithm>
#include <cstdio>
#include <optional>
#include <utility>
struct S { std::optional<int> o; };
void f(std::optional<int> &&x) { x.reset(); }
int main() {
  S a{1};
  if (a.o) {
    f(std::move(a.o));
    std::printf("%d\n", *a.o);
  }
}
