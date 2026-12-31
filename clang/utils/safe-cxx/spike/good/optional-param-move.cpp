#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
std::string f(std::optional<std::string> p) { if (!p) return ""; return std::move(*p); }
int main() { return 0; }
