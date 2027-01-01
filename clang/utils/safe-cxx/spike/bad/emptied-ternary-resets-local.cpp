// expect: dereferencing 'a', which may be null here
#include <cstdio>
#include <optional>
int main() {
  std::optional<int> a = 1, b = 2;
  bool c = true;
  if (a) {
    (c ? a : b).reset();
    std::printf("%d\n", *a);
  }
}
