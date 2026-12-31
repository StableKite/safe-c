#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
void f(std::optional<int> &p) { p = 3; int x = *p; p = x + 1; }
int main() { return 0; }
