// expect: dereferencing 'o', which may be null here
#include <optional>
#include <stdexcept>
void g();
int f(std::optional<int> o){ try { g(); } catch (const std::exception &) { return *o; } return 0; }
int main() { return 0; }
