// expect: dereferencing 'o', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::vector<std::optional<int>> &v) { int s = 0; for (auto &o : v) s += *o; return s; }
