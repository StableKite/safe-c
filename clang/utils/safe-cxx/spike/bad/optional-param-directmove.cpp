// expect: dereferencing an optional that may be empty
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> p) { return *std::move(p); }
