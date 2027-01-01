#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(const std::vector<std::optional<int>> &v) { const auto &o = v[0]; return o ? *o : 0; }
int main() { return 0; }
