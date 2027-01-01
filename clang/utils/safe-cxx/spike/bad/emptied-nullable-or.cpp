// expect: dereferencing _Nullable member 'p' without checking it
#include <memory>
struct R { std::unique_ptr<int> _Nullable p; bool drop() { p.reset(); return false; } int f() { if (!p || drop()) return 0; return *p; } };
int main() { return 0; }
