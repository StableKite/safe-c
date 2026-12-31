// expect: dereferencing 'p', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> p, const std::function<void(std::optional<int> &)> &g) { if (!p) return 0; g(p); return *p; }
