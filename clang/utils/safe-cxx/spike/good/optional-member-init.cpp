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
struct S { std::optional<int> o; explicit S(int n) : o(n) {} S() {} };
int f() { S s(3); return s.o.value(); }
int main() { return 0; }
