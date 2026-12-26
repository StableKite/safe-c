// Asks a thread, a stop token, an atomic and a weak_ptr about themselves.
// run:
#include <atomic>
#include <memory>
#include <stop_token>
#include <thread>
static bool can_stop(const std::stop_token &s) { return s.stop_possible(); }
int main() {
  std::jthread t([](std::stop_token) {});
  if (t.get_id() == std::this_thread::get_id())
    return 1;
  // 0 when the number is not known.
  if (std::jthread::hardware_concurrency() > 1000000)
    return 2;
  if (can_stop(std::stop_token()))
    return 3;
  std::atomic<int> a(1);
  if (!a.is_lock_free())
    return 4;
  std::shared_ptr<const int> p = std::make_shared<const int>(1);
  std::weak_ptr<const int> w = p;
  return w.use_count() == 1 ? 0 : 5;
}
