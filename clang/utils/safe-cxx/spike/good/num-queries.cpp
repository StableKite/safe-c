// Reads a bitset as text or a number, numeric limits, and what a random engine or distribution was built with.
// run:
#include <bitset>
#include <cmath>
#include <limits>
#include <random>
#include <string>
static std::string bits(const std::bitset<4> &b) { return b.to_string(); }
int main() {
  std::bitset<4> b(5);
  if (bits(b) != "0101" || b.to_ulong() != 5 || b.to_ullong() != 5)
    return 1;
  using L = std::numeric_limits<double>;
  if (!std::isinf(L::infinity()) || !std::isnan(L::quiet_NaN()) || !std::isnan(L::signaling_NaN()) || L::denorm_min() <= 0 || L::round_error() != 0.5)
    return 2;
  std::mt19937 g(1);
  if (std::mt19937::min() != 0 || g.max() != 0xffffffffu)
    return 3;
  std::random_device rd;
  if (rd.entropy() < 0 || std::random_device::min() >= std::random_device::max())
    return 4;
  std::uniform_int_distribution<int> i(1, 6);
  if (i.a() != 1 || i.b() != 6 || i.min() != 1 || i.max() != 6 || i(g) > i.max())
    return 5;
  std::uniform_real_distribution<double> r(0.0, 2.0);
  if (r.a() != 0.0 || r.b() != 2.0 || r.min() != 0.0 || r.max() != 2.0)
    return 6;
  std::normal_distribution<double> n(1.0, 3.0);
  return n.mean() == 1.0 && n.stddev() == 3.0 && n.min() < n.max() ? 0 : 7;
}
