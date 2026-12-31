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
std::optional<std::string> g(int);
std::optional<std::string> g(int n) { if (n) return std::string("a"); return std::nullopt; }
int f(U &u) { u.n = g(1); return int(u.n->size()); }
int main() { return 0; }
