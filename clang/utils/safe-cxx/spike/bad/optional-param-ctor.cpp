// expect: dereferencing 'o', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
struct S { explicit S(std::optional<int> &o) { o.reset(); } };
int f() { std::optional<int> o = 1; S s(o); return *o; }
