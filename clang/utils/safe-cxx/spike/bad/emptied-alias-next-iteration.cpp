// expect: dereferencing 'o', which may be null here
// The other name was made the last time around.
#include <optional>
struct [[clang::lifetime_params(a)]] Keep {
  std::optional<int> &r [[clang::lifetime(a)]];
  explicit Keep(std::optional<int> &o [[clang::lifetimebound]]) : r(o) {}
  void clear() { r.reset(); }
};
int main() {
  std::optional<int> o = 4;
  std::optional<Keep> k;
  int v = 0;
  for (int i = 0; i < 2; ++i) {
    if (!o)
      return v;
    if (k)
      k->clear();
    v += *o;
    k.emplace(o);
  }
  return v;
}
