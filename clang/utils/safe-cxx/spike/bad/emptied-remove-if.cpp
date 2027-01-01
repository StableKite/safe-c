// expect: std::remove_if on smart pointer elements
#include <algorithm>
#include <memory>
#include <vector>
void f(std::vector<std::unique_ptr<int>> &v){ (void)std::remove_if(v.begin(), v.end(), [](const std::unique_ptr<int> &p){ return *p == 0; }); }
int main() { return 0; }
