// expect: dereferencing 'o', which may be null here
#include <cstdio>
#include <optional>
struct W {
  std::optional<int> &o;
  explicit W(std::optional<int> &x) : o(x) {}
  void clear() { o.reset(); }
};
int main() {
  std::optional<int> o = 1;
  W w(o);
  if (o) {
    w.clear();
    std::printf("%d\n", *o);
  }
}
