// expect: dereferencing 'o', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
void clear(std::optional<int> &o) { o.reset(); }
int f() { std::optional<int> o = 3; clear(o); return *o; }
