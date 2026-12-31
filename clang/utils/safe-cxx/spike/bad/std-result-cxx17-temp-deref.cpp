// expect: dereferencing a result that may hold an error
// Nothing can have checked a call's result that has no name.
// flags: -std=c++17
#include <safe/result.hpp>
#include <string>
#include <system_error>

static safe::result<std::string> name(bool ok) {
  if (!ok)
    return safe::fail(std::errc::invalid_argument);
  return std::string("x");
}

int main(int argc, char **) {
  return static_cast<int>((*name(argc > 5)).size());
}
