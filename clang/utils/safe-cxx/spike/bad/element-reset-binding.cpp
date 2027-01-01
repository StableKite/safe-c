// expect: resetting an element
#include <map>
#include <memory>
void clear(std::map<int, std::unique_ptr<int>> &m) {
  for (auto &[k, p] : m)
    p.reset();
}
int main() {
  std::map<int, std::unique_ptr<int>> m;
  m.insert_or_assign(1, std::make_unique<int>(1));
  clear(m);
  return *m.at(1);
}
