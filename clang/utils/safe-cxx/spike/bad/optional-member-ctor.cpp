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
struct S { std::optional<int> o; int k = 0; explicit S(int n) : k(n) { k += *o; } };
int main() { return 0; }
