#include <optional>
struct S { std::optional<int> o; };
int use(int);
struct W { S s; int size() const { return 1; } }; int f(const W &w){ if (w.s.o) { use(w.size()); return *w.s.o; } return 0; }
int main() { return 0; }
