// A check holds until something can change the object through another name, and
// a name made on a later line can't.
#include <memory>
#include <optional>
#include <utility>
struct Obj {
  int n = 0;
  void add(int k) { n += k; }
};
template <class T> struct Result {
  T val;
  explicit Result(T &&v) : val(std::move(v)) {}
};
struct [[clang::lifetime_params(a)]] Keep {
  std::optional<int> &r [[clang::lifetime(a)]];
  explicit Keep(std::optional<int> &o [[clang::lifetimebound]]) : r(o) {}
  void clear() { r.reset(); }
};
Result<std::unique_ptr<Obj>> make(bool b) {
  auto o = std::make_unique<Obj>();
  o->add(1);
  if (b)
    o->add(2);
  for (int i = 0; i < 3; ++i)
    o->add(i);
  return Result<std::unique_ptr<Obj>>(std::move(o));
}
int main() {
  std::optional<int> o = 4, z = 5;
  int v = 0;
  if (o) {
    Keep other(z);
    other.clear();
    v += *o;
    Keep k(o);
    k.clear();
  }
  for (int i = 0; i < 2; ++i) {
    std::optional<int> p = i, q = i;
    Keep other(q);
    other.clear();
    v += *p;
    Keep k(p);
    k.clear();
  }
  return make(true).val->n + v == 11 ? 0 : 1;
}
