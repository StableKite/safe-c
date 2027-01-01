#include <optional>
#include <string>
#include <vector>
struct L { std::vector<std::string> v; void add(const std::string &s) { v.push_back(s); } }; int f(std::optional<int> o, L &l){ if (o) { l.add("x"); return *o; } return 0; }
int main() { return 0; }
