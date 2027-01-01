#include <optional>
int h(const std::optional<int> &o); int f(std::optional<int> o){ if (o) { h(o); return *o; } return 0; }
int main() { return 0; }
