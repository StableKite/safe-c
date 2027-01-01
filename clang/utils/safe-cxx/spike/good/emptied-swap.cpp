#include <optional>
#include <utility>
void g();
int f(std::optional<int> a, std::optional<int> b){ if (a && b) { std::swap(a, b); g(); return *a + *b; } return 0; }
int main() { return 0; }
