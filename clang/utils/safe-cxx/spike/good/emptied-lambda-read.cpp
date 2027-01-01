#include <optional>
int f(std::optional<int> o){ auto h = [&]{ return o ? *o : 0; }; if (o) { h(); return *o; } return 0; }
int main() { return 0; }
