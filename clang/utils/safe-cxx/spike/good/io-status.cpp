// Asks a directory entry and a file_status what kind of file a path names.
// run:
#include <filesystem>
#include <fstream>
namespace fs = std::filesystem;
static bool is_dir(const fs::path &p) {
  fs::file_status status = fs::status(p);
  return status.type() == fs::file_type::directory;
}
int main() {
  fs::path root = fs::temp_directory_path() / "safecxx-io-status";
  fs::remove_all(root);
  if (!fs::create_directories(root / "sub"))
    return 1;
  { std::ofstream a(root / "a.txt"); a << "aaa"; }
  if (!is_dir(root / "sub") || is_dir(root / "a.txt"))
    return 2;
  if ((fs::status(root).permissions() & fs::perms::owner_read) == fs::perms::none)
    return 3;
  int dirs = 0, bytes = 0;
  for (const fs::directory_entry &e : fs::directory_iterator(root)) {
    if (!e.exists() || e.is_symlink())
      return 4;
    if (e.status().type() == fs::file_type::directory && e.symlink_status().type() == fs::file_type::directory)
      ++dirs;
    else
      bytes += static_cast<int>(e.file_size());
  }
  fs::remove_all(root);
  return dirs == 1 && bytes == 3 ? 0 : 5;
}
