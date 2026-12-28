// Takes a path apart and compares it: every part is a path or string of its own.
// run:
#include <filesystem>
#include <string>
#include <string_view>
namespace fs = std::filesystem;
static fs::path normal(std::string s) { return fs::path(s).lexically_normal(); }
int main() {
  const fs::path p = "/usr/lib/../include/stdio.h", rel = "a/b";
  if (!p.has_root_directory() || p.has_root_name() || !p.has_root_path() || !p.has_relative_path())
    return 1;
  if (!p.has_parent_path() || !p.has_filename() || !p.has_stem() || !p.has_extension())
    return 2;
  if (!p.is_absolute() || p.is_relative() || !rel.is_relative() || rel.has_extension())
    return 3;
  if (p.root_name() != "" || p.root_directory() != "/" || p.root_path() != "/")
    return 4;
  if (p.relative_path() != "usr/lib/../include/stdio.h" || normal("/usr/lib/../include/stdio.h") != "/usr/include/stdio.h")
    return 5;
  if (fs::path("/a/b/c").lexically_relative("/a") != "b/c" || fs::path("/a/b").lexically_proximate("/a") != "b")
    return 6;
  if (rel.generic_string() != "a/b" || rel.u8string() != u8"a/b" || rel.generic_u8string() != u8"a/b")
    return 7;
  if (rel.wstring() != L"a/b" || rel.u16string() != u"a/b" || rel.u32string() != U"a/b")
    return 8;
  if (rel.generic_wstring() != L"a/b" || rel.generic_u16string() != u"a/b" || rel.generic_u32string() != U"a/b")
    return 9;
  if (rel.compare(rel) != 0 || rel.compare(std::string_view("a/c")) >= 0 || rel.compare(std::string("a/a")) <= 0)
    return 10;
  return 0;
}
