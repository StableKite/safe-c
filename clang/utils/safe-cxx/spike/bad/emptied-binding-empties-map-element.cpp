// expect: resetting an element
#include <cstdio>
#include <map>
#include <memory>
int main() {
  std::map<int, std::unique_ptr<int>> m;
  m.insert_or_assign(1, std::make_unique<int>(1));
  for (auto &[k, p] : m)
    p.reset();
  std::printf("%d\n", *m.at(1));
}
