#include <optional>
struct U { std::optional<int> n; };
struct Log { int k = 0; explicit Log(int l) : k(l) {} Log &put(int x) { k += x; return *this; } ~Log() { k = 0; } };
int f(const U &u) { if (!u.n) return 0; Log(1).put(*u.n).put(2); return *u.n; }
int main() { return 0; }
