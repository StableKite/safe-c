// expect: dereferencing 'p', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> p) { std::optional<int> o = 1; o.swap(p); std::swap(o, p); return *p; }
