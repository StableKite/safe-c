// Reading the value of an expected that holds an error stops at run time. A member is not checked when compiling.
#include <expected>
#include <string>
struct Parsed {
  std::expected<int, std::string> value;
};
Parsed parse(const std::string &s) {
  if (s.empty())
    return {std::unexpected(std::string("empty"))};
  return {(int)s.size()};
}
int main() {
  Parsed p = parse("");
  return *p.value;
}
