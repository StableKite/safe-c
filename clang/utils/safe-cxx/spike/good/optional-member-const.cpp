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
int len(const U &u) { return u.k; }
int f(const U &u) { if (!u.n) return 0; std::string s = *u.n; s.push_back('a'); return int(u.n->size() + s.size()); }
int main() { return 0; }
