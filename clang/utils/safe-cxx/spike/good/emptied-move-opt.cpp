#include <optional>
#include <string>
#include <utility>
void h(std::optional<std::string> o); int f(std::optional<std::string> o){ if (o) { int n = int(o->size()); h(std::move(o)); return n; } return 0; }
int main() { return 0; }
