// A smart pointer argument proven non-null, also through library functions
// that build an object or call a function out of sight.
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
struct Counter {
  int n = 0;
  explicit Counter(UP _Nullable q) : n(q ? 1 : 0) {}
};
UP make() { return std::make_unique<T>(); }
UP pass(UP p) { return p; }
int use(UP p) { return p->v; }
int main() {
  auto h = std::make_unique<Holder>(make());
  auto c = std::make_unique<Counter>(nullptr);
  std::vector<Counter> v;
  v.emplace_back(nullptr);
  std::vector<Holder> w;
  w.emplace_back(pass(make()));
  std::map<int, UP> m;
  m.emplace(1, make());
  std::optional<Holder> o(make());
  std::function<int(UP)> f = use;
  std::function<void(UP &)> g = [](UP &p) { p->v = 2; };
  UP p = make();
  g(p);
  if (!p)
    return 1;
  int n = f(std::move(p)) + h->get() + w.at(0).get() + v.at(0).n + c->n;
  if (o)
    n += o->get();
  return n == 5 ? 0 : 1;
}
