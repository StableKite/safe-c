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
void f(U &u) { if (u.n) *u.n = "b"; if (u.n) u.n->push_back('c'); }
int main() { return 0; }
