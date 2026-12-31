// expect: that is not _Nullable in the method it overrides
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
struct B {
  virtual void f(UP &p) const { p = std::make_unique<T>(); }
  virtual ~B() = default;
};
struct D : B {
  void f(UP _Nullable &p) const override { p.reset(); }
};
int run(const B &b) {
  auto p = std::make_unique<T>();
  b.f(p);
  return p->v;
}
int main() { return run(D()); }
