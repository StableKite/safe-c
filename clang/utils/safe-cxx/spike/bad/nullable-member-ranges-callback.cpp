// expect: dereferencing _Nullable member 'p' without checking it
#include <optional>
#include <string>
#include <vector>
#include <memory>
#include <functional>
#include <algorithm>
struct U { std::optional<int> n; };
struct W { U u; void clear() { u.n.reset(); } };
struct P { std::unique_ptr<int> _Nullable p; };
int f(P &a, std::vector<int> &v) { if (!a.p) return 0; std::ranges::for_each(v, [&a](int) { a.p.reset(); }); return *a.p; }
int main() { return 0; }
