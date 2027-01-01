#include <optional>
#include <string>
#include <vector>
int f(std::vector<std::optional<int>> &v) { auto &r = v[0]; if (!r) r = 4; return *r; }
int main() { return 0; }
