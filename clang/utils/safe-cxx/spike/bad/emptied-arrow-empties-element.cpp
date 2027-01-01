// expect: resetting an element
#include <cstdio>
#include <memory>
#include <vector>
int main() {
  std::vector<std::unique_ptr<int>> v;
  v.push_back(std::make_unique<int>(1));
  v.begin()->reset();
  std::printf("%d\n", *v[0]);
}
