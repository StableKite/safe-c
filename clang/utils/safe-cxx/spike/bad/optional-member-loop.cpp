// expect: which may be null here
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
int f(const std::vector<int> &v) { int s = 0; for (int x : v) { U u; if (s > 3) s += int(u.n->size()) + x; if (u.n) s++; } return s; }
int main() { return 0; }
