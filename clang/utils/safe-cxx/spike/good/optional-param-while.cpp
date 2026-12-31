#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
std::optional<int> next(int n) { return n > 3 ? std::optional<int>(n) : std::nullopt; }
int f(std::optional<int> p) { int s = 0; while (p) { s += *p; p = next(s); } return s; }
int main() { return 0; }
