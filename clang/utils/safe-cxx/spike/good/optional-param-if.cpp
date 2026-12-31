#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(const std::optional<std::string> &p) { if (p) return int(p->size()); return 0; }
int main() { return 0; }
