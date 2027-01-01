// expect: releasing an element
#include <memory>
#include <vector>
int *take(std::vector<std::unique_ptr<int>> &v) {
  for (auto &p : v)
    return p.release();
  return nullptr;
}
int main() {
  std::vector<std::unique_ptr<int>> v;
  v.push_back(std::make_unique<int>(1));
  take(v);
  return *v[0];
}
