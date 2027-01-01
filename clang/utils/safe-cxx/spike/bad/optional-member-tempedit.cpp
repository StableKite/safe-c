// expect: which may be null here
#include <optional>
struct U { std::optional<int> n; };
struct [[clang::lifetime_params(a)]] Edit { U &u [[clang::lifetime(a)]]; explicit Edit(U &x [[clang::lifetimebound]]) : u(x) {} int clear(int k) { u.n.reset(); return k; } };
int f(U &u) { if (!u.n) return 0; Edit(u).clear(1); return *u.n; }
int main() { return 0; }
