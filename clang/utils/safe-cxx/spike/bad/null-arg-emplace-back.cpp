// expect: passing a smart pointer that may be null to a function that cannot be seen here
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <vector>
struct T { int v = 1; };
using UP = std::unique_ptr<T>;
struct Holder {
  UP p;
  explicit Holder(UP q) : p(std::move(q)) {}
  int get() const { return p->v; }
};
int main() {
  std::vector<Holder> v;
  v.emplace_back(nullptr);
  return v.at(0).get();
}
