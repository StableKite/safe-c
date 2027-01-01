// expect: dereferencing 'o', which may be null here
#include <optional>
bool take(std::optional<int> &o); int f(std::optional<int> o){ if (!o || take(o)) return 0; return *o; }
int main() { return 0; }
