// Reads the number and the text of an error_condition, and a category's text for a number.
// run:
#include <string>
#include <system_error>
static std::string text(const std::error_condition &c) { return c.message(); }
int main() {
  std::error_condition c = std::make_error_condition(std::errc::no_such_file_or_directory);
  if (!c || c.value() != static_cast<int>(std::errc::no_such_file_or_directory))
    return 1;
  std::string s = std::generic_category().message(c.value());
  return !s.empty() && s == text(c) ? 0 : 2;
}
