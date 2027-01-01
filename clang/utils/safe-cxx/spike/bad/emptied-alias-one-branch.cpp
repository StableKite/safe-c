// expect: dereferencing 'o', which may be null here
// The other name was made on one path.
#include <optional>
struct [[clang::lifetime_params(a)]] Keep {
  std::optional<int> &r [[clang::lifetime(a)]];
  explicit Keep(std::optional<int> &o [[clang::lifetimebound]]) : r(o) {}
  void clear() { r.reset(); }
};
int main(int argc, char **) {
  std::optional<int> o = 4, z = 5;
  Keep k(argc > 0 ? o : z);
  if (!o)
    return 0;
  k.clear();
  return *o;
}
