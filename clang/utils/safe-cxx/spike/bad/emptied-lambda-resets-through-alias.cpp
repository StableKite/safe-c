// expect: dereferencing 'o', which may be null here
#include <cstdio>
#include <optional>
int main() {
  std::optional<int> o = 1;
  auto f = [&] { auto &r = o; r.reset(); };
  if (o) {
    f();
    std::printf("%d\n", *o);
  }
}
