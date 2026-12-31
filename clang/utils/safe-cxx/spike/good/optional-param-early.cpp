#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> p) { if (!p.has_value()) return 0; return *p; }
int main() { return 0; }
