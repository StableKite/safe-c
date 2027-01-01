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
int f(U &u, std::optional<std::string> p) { u.n = std::string("a"); std::swap(u.n, p); return int(u.n->size()); }
int main() { return 0; }
