#include <memory>
#include <optional>
struct S { std::optional<int> o; };
struct H { std::unique_ptr<S> s = std::make_unique<S>(); S t; int n() const { return 1; } int f() { if (t.o) { int k = n(); return *t.o + k; } return 0; } };
int main() { return 0; }
