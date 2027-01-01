// expect: dereferencing 'o', which may be null here
#include <optional>
#include <stdexcept>
void g();
int f(std::optional<int> o){ if (!o) return 0; try { o.reset(); g(); o = 1; } catch (const std::exception &) { } return *o; }
int main() { return 0; }
