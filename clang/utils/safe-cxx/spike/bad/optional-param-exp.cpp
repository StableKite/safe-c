// expect: dereferencing 'p', which may hold an error here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::expected<int, int> p) { return *p; }
