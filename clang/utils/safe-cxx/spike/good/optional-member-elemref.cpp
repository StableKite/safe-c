#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <map>
#include <utility>
#include <memory>
#include <algorithm>
#include <exception>
struct U { std::optional<std::string> n; int k = 0; void touch(); };
void U::touch() { n.reset(); }
int f(const std::vector<std::optional<int>> &v) { const auto &o = v[0]; return o ? *o : 0; }
int main() { return 0; }
