// expect: resetting an element
#include <cstdio>
#include <memory>
#include <vector>
int main() {
  std::vector<std::unique_ptr<int>> v;
  v.push_back(std::make_unique<int>(1));
  bool c = true;
  (c ? v[0] : v[0]).reset();
  std::printf("%d\n", *v[0]);
}
