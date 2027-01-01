#include <optional>
void g();
int f(std::optional<int> o){ std::optional<int> q = o; int n = o.value_or(1); if (o) { g(); n += o.value_or(2); return *o + n; } return 0; }
int main() { return 0; }
