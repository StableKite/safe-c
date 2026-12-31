// expect: dereferencing 'o', which may be null here
#include <optional>
#include <expected>
#include <string>
#include <functional>
#include <vector>
#include <algorithm>
#include <utility>
template <class T> T get(std::optional<T> o) { return *o; }
int f() { return get<int>({}); }
