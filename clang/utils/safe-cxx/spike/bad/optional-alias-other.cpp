// expect: which may be null here
#include <optional>
#include <string>
#include <vector>
int f() { std::optional<int> o = 3; auto &r = o; if (!o) return 0; r.reset(); return *o; }
int main() { return 0; }
