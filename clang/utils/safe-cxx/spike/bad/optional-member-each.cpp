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
int f(U &u, std::vector<int> &v) { if (!u.n) return 0; std::ranges::for_each(v, [&u](int) { u.n.reset(); }); return int(u.n->size()); }
int main() { return 0; }
