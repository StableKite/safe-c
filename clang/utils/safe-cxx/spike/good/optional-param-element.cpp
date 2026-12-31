#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::vector<std::optional<int>> &v) { int s = 0; for (auto &o : v) if (o) s += *o; return s; }
int main() { return 0; }
