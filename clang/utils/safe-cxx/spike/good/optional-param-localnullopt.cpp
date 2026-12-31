#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
std::optional<int> g(int n) { return n; }
int f(int n) { auto o = g(n); if (std::nullopt == o) return 0; return *o; }
int main() { return 0; }
