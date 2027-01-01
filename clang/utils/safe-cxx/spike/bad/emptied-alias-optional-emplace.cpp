// expect: dereferencing 'o', which may be null here
// An element built in place keeps a reference to what it was given.
#include <optional>
struct [[clang::lifetime_params(a)]] Keep {
  std::optional<int> &r [[clang::lifetime(a)]];
  explicit Keep(std::optional<int> &o [[clang::lifetimebound]]) : r(o) {}
  void clear() { r.reset(); }
};
int main() {
  std::optional<int> o = 4;
  std::optional<Keep> k;
  k.emplace(o);
  if (!o)
    return 0;
  k->clear();
  return *o;
}
