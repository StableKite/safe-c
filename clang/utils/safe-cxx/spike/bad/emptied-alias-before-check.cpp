// expect: dereferencing 'o', which may be null here
// The other name was made before the check.
#include <optional>
struct [[clang::lifetime_params(a)]] Keep {
  std::optional<int> &r [[clang::lifetime(a)]];
  explicit Keep(std::optional<int> &o [[clang::lifetimebound]]) : r(o) {}
  void clear() { r.reset(); }
};
int main() {
  std::optional<int> o = 4;
  Keep k(o);
  if (!o)
    return 0;
  k.clear();
  return *o;
}
