// expect: dereferencing 'o', which may be null here
// An element built in place keeps a reference to what it was given.
#include <optional>
#include <vector>
struct [[clang::lifetime_params(a)]] Keep {
  std::optional<int> &r [[clang::lifetime(a)]];
  explicit Keep(std::optional<int> &o [[clang::lifetimebound]]) : r(o) {}
  void clear() { r.reset(); }
};
int main() {
  std::optional<int> o = 4;
  std::vector<Keep> v;
  v.emplace_back(o);
  if (!o)
    return 0;
  v[0].clear();
  return *o;
}
