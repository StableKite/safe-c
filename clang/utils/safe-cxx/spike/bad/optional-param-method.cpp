// expect: dereferencing 'o', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
struct S { int k(const std::optional<std::string> &o) const { return int(o->size()); } };
