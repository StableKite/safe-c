#include <optional>
#include <stdexcept>
void g();
int f(std::optional<int> o){ if (!o) return 0; try { g(); } catch (const std::exception &) { return *o; } return *o; }
int main() { return 0; }
