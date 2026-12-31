// expect: dereferencing 'p', which may be null here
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
void empty(UP _Nullable &p) { p.reset(); }
int main() {
  std::function<void(UP &)> f = empty;
  auto p = std::make_unique<T>();
  f(p);
  return p->v;
}
