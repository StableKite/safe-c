#include <map>
#include <memory>
int f(const std::map<int, std::unique_ptr<int>> &m){ int n = 0; for (auto &[k, p] : m) n += k + *p; return n; }
int main() { return 0; }
