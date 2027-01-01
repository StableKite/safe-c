#include <memory>
#include <optional>
#include <vector>
struct Slot { std::unique_ptr<int> _Nullable p; };
void fill(std::vector<std::unique_ptr<int>> &v) { for (auto &p : v) p = std::make_unique<int>(2); }
void drop(std::vector<Slot> &v) { for (auto &s : v) s.p.reset(); }
void none(std::vector<std::optional<int>> &v) { for (auto &o : v) o.reset(); }
int main() { return 0; }
