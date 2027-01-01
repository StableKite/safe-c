// expect: dereferencing 'o', which may be null here
#include <cstdio>
#include <optional>
bool take(std::optional<int> &o) { o.reset(); return true; }
int main() {
  std::optional<int> o = 1;
  if (o && take(o))
    std::printf("%d\n", *o);
}
