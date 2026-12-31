#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> p) { if (!p) return 0; return *std::move(p); }
int main() { return 0; }
