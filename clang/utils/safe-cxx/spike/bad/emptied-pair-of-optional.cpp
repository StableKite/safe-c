// expect: dereferencing 'a.first', which may be null here
#include <cstdio>
#include <optional>
#include <utility>
void g(std::pair<std::optional<int>, int> &x) { x.first.reset(); }
int main() {
  std::pair<std::optional<int>, int> a{1, 2};
  if (a.first) {
    g(a);
    std::printf("%d\n", *a.first);
  }
}
