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
int f(const U &a, const U &b) { if (!a.n) return 0; return int(b.n->size()); }
int main() { return 0; }
