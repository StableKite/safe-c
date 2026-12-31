#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int len(const std::optional<int> &o) { return o ? *o : 0; }
int f(std::optional<int> p) { if (!p) return 0; int n = len(p); return *p + n; }
int main() { return 0; }
