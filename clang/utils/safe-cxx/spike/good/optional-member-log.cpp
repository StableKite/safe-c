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
void log(const std::string &s) { std::string t = s; t.push_back('x'); }
int f(const U &u) { if (!u.n) return 0; log(std::string("x")); return int(u.n->size()); }
int main() { return 0; }
