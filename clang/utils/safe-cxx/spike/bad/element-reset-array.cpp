// expect: resetting an element
#include <array>
#include <memory>
void clear(std::array<std::unique_ptr<int>, 2> &v) {
  for (auto &p : v)
    p.reset();
}
int main() {
  std::array<std::unique_ptr<int>, 2> v = {std::make_unique<int>(1), std::make_unique<int>(2)};
  clear(v);
  return *v[0];
}
