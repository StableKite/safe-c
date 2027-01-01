// expect: std::move on smart pointer elements
#include <algorithm>
#include <iterator>
#include <memory>
#include <vector>
int f(){ std::vector<std::unique_ptr<int>> v, w; v.push_back(std::make_unique<int>(1)); std::ranges::move(v, std::back_inserter(w)); return *v[0]; }
int main() { return 0; }
