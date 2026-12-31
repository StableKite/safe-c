// expect: which may be null here
#include <optional>
#include <string>
#include <vector>
int f() { std::optional<int> o = 3; const auto &r = o; if (!r) return 0; o.reset(); return *r; }
int main() { return 0; }
