// expect: dereferencing 'o', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f() { auto g = [](auto o) { return *o; }; return g(std::optional<int>{}); }
