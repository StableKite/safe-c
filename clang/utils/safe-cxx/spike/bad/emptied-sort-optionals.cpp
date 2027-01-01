// expect: dereferencing 'o', which may be null here
#include <algorithm>
#include <cstdio>
#include <optional>
#include <vector>
int main() {
  std::vector<std::optional<int>> v{1, std::nullopt};
  auto &o = v[0];
  if (o) {
    std::sort(v.begin(), v.end());
    std::printf("%d\n", *o);
  }
}
