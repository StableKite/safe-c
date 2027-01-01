// expect: dereferencing 'o', which may be null here
#include <optional>
bool take(std::optional<int> &o); int f(std::optional<int> o, bool b){ if (o && b && take(o)) return *o; return 0; }
int main() { return 0; }
