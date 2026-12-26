// Asks what kind of file a path or a directory entry names, and about links, times and free space.
// run:
#include <filesystem>
#include <fstream>
#include <system_error>
namespace fs = std::filesystem;
static bool plain(const fs::path &p) {
  return !fs::is_fifo(p) && !fs::is_socket(p) && !fs::is_block_file(p) && !fs::is_character_file(p) && !fs::is_other(p);
}
int main() {
  fs::path root = fs::temp_directory_path() / "safecxx-io-kinds";
  fs::remove_all(root);
  if (!fs::create_directories(root))
    return 1;
  { std::ofstream a(root / "a.txt"); a << "aaa"; }
  if (!plain(root / "a.txt") || !fs::is_character_file("/dev/null") || !fs::is_other("/dev/null"))
    return 2;
  if (fs::hard_link_count(root / "a.txt") != 1 || !fs::equivalent(root / "a.txt", root / "." / "a.txt"))
    return 3;
  if (!fs::status_known(fs::status(root)) || !fs::current_path().is_absolute())
    return 4;
  fs::space_info room = fs::space(root);
  if (room.capacity == 0 || room.free > room.capacity || room.available > room.capacity)
    return 5;
  std::error_code ec;
  if (fs::hard_link_count(root / "missing", ec); !ec)
    return 6;
  if (fs::current_path(ec).empty() || ec)
    return 7;
  int files = 0;
  for (const fs::directory_entry &e : fs::directory_iterator(root)) {
    if (e.is_fifo() || e.is_socket() || e.is_block_file() || e.is_character_file() || e.is_other())
      return 8;
    if (e.hard_link_count() == 1 && e.last_write_time() == fs::last_write_time(e.path()))
      ++files;
  }
  fs::remove_all(root);
  return files == 1 ? 0 : 9;
}
