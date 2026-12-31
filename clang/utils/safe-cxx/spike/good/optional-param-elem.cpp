#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(const std::vector<std::optional<int>> &v) { return v[0] ? *v[0] : 0; }
int main() { return 0; }
