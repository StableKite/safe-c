// expect: dereferencing 'p', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(const std::optional<int> &p) { return *p; }
