#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> p) { if (std::nullopt != p) return *p; return 0; }
int main() { return 0; }
