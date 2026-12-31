#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(const std::expected<int, int> &e) { if (!e) return e.error(); return *e; }
int main() { return 0; }
