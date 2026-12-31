// expect: dereferencing 'p', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
int f(std::optional<std::string> p) { return (*p)[0]; }
