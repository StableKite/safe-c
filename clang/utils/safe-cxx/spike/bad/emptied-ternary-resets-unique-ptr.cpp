// expect: dereferencing 'a', which may be null here
#include <cstdio>
#include <memory>
int main() {
  auto a = std::make_unique<int>(1), b = std::make_unique<int>(2);
  bool c = true;
  (c ? a : b).reset();
  std::printf("%d\n", *a);
}
