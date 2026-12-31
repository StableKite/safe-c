// expect: dereferencing an optional that may be empty
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
std::optional<int> g(int n) { return n; }
int f(int n) { return *g(n); }
