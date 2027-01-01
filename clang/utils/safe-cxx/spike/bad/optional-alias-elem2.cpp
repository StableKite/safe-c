// expect: which may be null here
#include <optional>
#include <string>
#include <vector>
int f(std::vector<std::optional<int>> &v) { auto &r = v[0]; auto &s = v[0]; if (!r) return 0; s = std::nullopt; return *r; }
int main() { return 0; }
