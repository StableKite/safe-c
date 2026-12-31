// expect: dereferencing 'o', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f() { auto g = [](std::optional<int> o) { return *o; }; return g({}); }
