#include <memory>
#include <vector>
void f(std::vector<std::unique_ptr<int>> &v){ std::erase_if(v, [](const std::unique_ptr<int> &p){ return *p == 0; }); }
int main() { return 0; }
