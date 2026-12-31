// expect: dereferencing 'p', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<std::vector<int>> p) { int s = 0; for (int i : *p) s += i; return s; }
