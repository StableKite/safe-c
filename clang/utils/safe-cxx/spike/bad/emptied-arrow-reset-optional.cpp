// expect: dereferencing 'o', which may be null here
#include <cstdio>
#include <memory>
#include <optional>
int main() {
  auto p = std::make_unique<std::optional<int>>(1);
  auto &o = *p;
  if (o) {
    p->reset();
    std::printf("%d\n", *o);
  }
}
