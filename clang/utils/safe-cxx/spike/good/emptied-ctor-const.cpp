#include <optional>
void g();
struct K { int a = 0; explicit K(const std::optional<int> &o) : a(o.value_or(0)) {} }; int f(std::optional<int> o){ K k(o); if (o) { g(); return *o + k.a; } return 0; }
int main() { return 0; }
