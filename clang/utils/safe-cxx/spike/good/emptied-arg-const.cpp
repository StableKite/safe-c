#include <memory>
#include <optional>
struct S { std::optional<int> o; };
struct H { std::unique_ptr<S> s = std::make_unique<S>(); S t; }; int look(const H &h); int f(const H &h) { if (h.t.o) { int k = look(h); return *h.t.o + k; } return 0; }
int main() { return 0; }
