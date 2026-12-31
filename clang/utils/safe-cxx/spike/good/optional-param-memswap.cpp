#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> p) { std::optional<int> o = 1, q = 2; o.swap(p); o = 3; q.swap(o); return *p + *q + *o; }
int main() { return 0; }
