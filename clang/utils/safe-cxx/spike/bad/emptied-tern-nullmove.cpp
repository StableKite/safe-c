// expect: dereferencing _Nullable member 'p' without checking it
#include <memory>
#include <utility>
struct Q { std::unique_ptr<int> _Nullable p; };
int f(Q &a, Q &b, bool c){ if (a.p) { auto x = std::move((c ? a : b).p); return *a.p; } return 0; }
int main() { return 0; }
