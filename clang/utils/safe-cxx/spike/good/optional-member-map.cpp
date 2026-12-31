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
int f(const std::map<int, U> &m) { int s = 0; for (const auto &[k, u] : m) if (u.n) s += k + int(u.n->size()); return s; }
int main() { return 0; }
