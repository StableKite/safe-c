// expect: the constructor the compiler writes for 'R', which leaves non-null member 'p' empty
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
int main() { std::map<int,R> m; m[1].n = 2; return *m.at(1).p; }
