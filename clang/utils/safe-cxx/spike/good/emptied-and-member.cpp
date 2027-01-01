#include <memory>
struct Q { std::unique_ptr<int> _Nullable p; };
int f(const Q &s, int b){ if (s.p && b && *s.p) return *s.p; return 0; }
int main() { return 0; }
