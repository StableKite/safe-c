#include <memory>
#include <vector>
int f(std::vector<std::unique_ptr<int>> &v){ int n = 0; for (auto &p : v) n += *p; return n; }
int main() { return 0; }
