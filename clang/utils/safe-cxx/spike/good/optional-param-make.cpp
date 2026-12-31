#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f() { return *std::make_optional(3) + *std::optional<int>(4); }
int main() { return 0; }
