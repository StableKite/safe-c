#include <optional>
#include <string>
#include <utility>
struct H { std::optional<std::string> n; }; H mk(std::optional<std::string> n){ if (n) { auto k = n->size(); H h{std::move(n)}; (void)k; return h; } return {}; }
int main() { return 0; }
