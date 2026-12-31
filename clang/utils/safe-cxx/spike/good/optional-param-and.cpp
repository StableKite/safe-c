#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
bool f(const std::optional<int> &p) { return p && *p > 3; }
int main() { return 0; }
