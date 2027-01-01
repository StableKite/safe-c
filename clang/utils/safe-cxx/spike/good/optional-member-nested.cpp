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
struct W { U u; };
int f(const W &w) { if (!w.u.n) return 0; return int(w.u.n->size()); }
int main() { return 0; }
