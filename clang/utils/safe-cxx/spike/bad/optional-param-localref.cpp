// expect: dereferencing 'q', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> p) { const std::optional<int> &q = p; return *q; }
