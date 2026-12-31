// expect: dereferencing a result that may hold an error
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
std::expected<int, int> g(int n) { return n; }
int f(int n) { return *g(n); }
