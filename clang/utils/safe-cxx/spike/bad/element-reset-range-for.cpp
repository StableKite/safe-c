// expect: resetting an element
// A range-for names each element, which the caller reads unchecked.
#include <memory>
#include <vector>
void clear(std::vector<std::unique_ptr<int>> &v) {
  for (auto &p : v)
    p.reset();
}
int main() {
  std::vector<std::unique_ptr<int>> v;
  v.push_back(std::make_unique<int>(1));
  clear(v);
  return *v[0];
}
