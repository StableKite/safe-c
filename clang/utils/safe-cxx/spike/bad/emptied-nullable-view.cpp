// expect: dereferencing 'a', which may be null here
#include <memory>
struct W { std::unique_ptr<int> _Nullable &p; explicit W(std::unique_ptr<int> _Nullable &x) : p(x) {} void clear() { p.reset(); } }; int f(){ std::unique_ptr<int> a = std::make_unique<int>(1); W w(a); if (a) { w.clear(); return *a; } return 0; }
int main() { return 0; }
