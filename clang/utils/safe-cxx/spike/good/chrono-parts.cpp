// Reads the fields of calendar dates, and the limits of durations and time points.
// run:
#include <chrono>
#include <ctime>
using namespace std::chrono;
static bool in_leap_year(const year_month_day &d) { return d.ok() && d.year().is_leap(); }
int main() {
  year_month_day d(year(2024), month(2), day(29));
  if (!in_leap_year(d) || d.month() != month(2) || d.day() != day(29))
    return 1;
  if (!d.year().ok() || !d.month().ok() || !d.day().ok() || month(13).ok() || day(32).ok())
    return 2;
  year_month ym(year(2025), month(1));
  if (!ym.ok() || ym.year() != year(2025) || ym.month() != January)
    return 3;
  month_day md(month(4), day(31));
  if (md.ok() || md.month() != April || md.day() != day(31))
    return 4;
  if (year::min() >= year::max())
    return 5;
  if (seconds::zero().count() != 0 || seconds::min() >= seconds::zero() || seconds::max() <= seconds::zero())
    return 6;
  if (steady_clock::now() <= steady_clock::time_point::min() || steady_clock::now() >= steady_clock::time_point::max())
    return 7;
  std::time_t t = system_clock::to_time_t(system_clock::now());
  return t > 0 ? 0 : 8;
}
