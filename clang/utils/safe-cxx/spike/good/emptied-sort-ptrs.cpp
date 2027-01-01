#include <algorithm>
#include <memory>
#include <vector>
void f(std::vector<std::unique_ptr<int>> &v){ std::sort(v.begin(), v.end(), [](const auto &a, const auto &b){ return *a < *b; }); }
int main() { return 0; }
