#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> p) { if (!p) return 0; const auto &q = std::as_const(p); return q ? *p + *q : 0; }
int main() { return 0; }
