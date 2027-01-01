// expect: dereferencing 'o', which may be null here
#include <optional>
int f(std::optional<int> o, int n){ if (o) { (++n, o).reset(); return *o; } return 0; }
int main() { return 0; }
