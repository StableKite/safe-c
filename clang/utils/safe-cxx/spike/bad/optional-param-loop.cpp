// expect: dereferencing 'p', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<int> p) { int s = 0; if (!p) return 0; for (int i = 0; i < 3; ++i) { s += *p; p.reset(); } return s; }
