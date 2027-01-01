#include <optional>
struct S { std::optional<int> o; };
void g();
int f(S &s){ auto &o = s.o; if (o) { g(); return *o; } return 0; }
int main() { return 0; }
