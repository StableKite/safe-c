// expect: dereferencing 'a', which may be null here
#include <optional>
int f(std::optional<int> a, std::optional<int> b, bool c){ if (a) { (c ? a : b) = std::nullopt; return *a; } return 0; }
int main() { return 0; }
