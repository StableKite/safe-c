#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> &p) { p.emplace(4); return *p; }
int main() { return 0; }
