// expect: dereferencing _Nullable member 'p' without checking it
#include <memory>
#include <stdexcept>
struct Q { std::unique_ptr<int> _Nullable p; };
void g();
int f(Q &s){ try { g(); } catch (const std::exception &) { return *s.p; } return 0; }
int main() { return 0; }
