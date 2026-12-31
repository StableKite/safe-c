// expect: swapping an element with a value that may be null
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <deque>
#include <functional>
#include <list>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>
using U = std::unique_ptr<int>; using SP = std::shared_ptr<int>;
struct R { U p; int n = 0; };
struct Slot { U _Nullable p; };
inline U mk() { return std::make_unique<int>(1); }
int main() { std::vector<U> v; v.push_back(mk()); U _Nullable q; std::swap(v[0], q); return *v[0]; }
