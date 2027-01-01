// expect: dereferencing _Nullable member 'p' without checking it
#include <memory>
struct Q { std::unique_ptr<int> _Nullable p; };
int f(Q &a, Q &b, bool c){ if (a.p) { (c ? a.p : b.p).reset(); return *a.p; } return 0; }
int main() { return 0; }
