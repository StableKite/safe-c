// expect: dereferencing _Nullable member 'p' without checking it
#include <cstdio>
#include <memory>
struct S { std::unique_ptr<int> _Nullable p; };
int main() {
  S s{std::make_unique<int>(1)};
  if (s.p) {
    auto &[q] = s;
    q.reset();
    std::printf("%d\n", *s.p);
  }
}
