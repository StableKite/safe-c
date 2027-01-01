// expect: std::move on smart pointer elements
#include <algorithm>
#include <cstdio>
#include <iterator>
#include <memory>
#include <utility>
#include <vector>
int main() {
  std::vector<std::unique_ptr<int>> v, w;
  v.push_back(std::make_unique<int>(1));
  std::move(v.begin(), v.end(), std::back_inserter(w));
  std::printf("%d\n", *v[0]);
}
