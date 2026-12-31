// expect: storing a smart pointer that may be null as an element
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
int main() { std::vector<SP> v; v.push_back(std::make_shared<int>(1)); SP _Nullable n; std::fill(v.begin(), v.end(), n); return *v[0]; }
