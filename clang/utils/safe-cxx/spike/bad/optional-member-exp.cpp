// expect: which may hold an error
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
struct X { std::expected<int, int> e; };
int f(const X &x) { return *x.e; }
int main() { return 0; }
