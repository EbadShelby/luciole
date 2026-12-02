#include "browser/file_groups.h"

#include <glib.h>
#include <limits>
#include <memory>
#include <stdexcept>

namespace {
  using DateTime = std::unique_ptr<GDateTime, decltype(&g_date_time_unref)>;
}

luciole::DateGroups::DateGroups(std::int64_t now) {
  const DateTime date(g_date_time_new_from_unix_local(now), g_date_time_unref);
  if (!date) {
    throw std::invalid_argument("invalid grouping date");
  }
  const DateTime today(
      g_date_time_new_local(
          g_date_time_get_year(date.get()), g_date_time_get_month(date.get()), g_date_time_get_day_of_month(date.get()),
          0, 0, 0
      ),
      g_date_time_unref
  );
  const DateTime month(
      g_date_time_new_local(g_date_time_get_year(date.get()), g_date_time_get_month(date.get()), 1, 0, 0, 0),
      g_date_time_unref
  );
  if (!today || !month) {
    throw std::invalid_argument("unavailable local calendar boundary");
  }
  const auto days = [&](int count) {
    const DateTime value(g_date_time_add_days(today.get(), count), g_date_time_unref);
    return g_date_time_to_unix(value.get());
  };
  const DateTime lastMonth(g_date_time_add_months(month.get(), -1), g_date_time_unref);
  const int weekday = g_date_time_get_day_of_week(today.get());
  m_boundaries = {
      days(1),
      days(0),
      days(-1),
      days(1 - weekday),
      days(-6 - weekday),
      g_date_time_to_unix(month.get()),
      g_date_time_to_unix(lastMonth.get())
  };
}

luciole::DateGroup luciole::DateGroups::group(std::optional<std::uint64_t> seconds) const {
  if (!seconds || *seconds > static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max())) {
    return DateGroup::Unknown;
  }
  const auto value = static_cast<std::int64_t>(*seconds);
  for (std::size_t i = 0; i < m_boundaries.size(); ++i) {
    if (value >= m_boundaries[i]) {
      return static_cast<DateGroup>(i);
    }
  }
  return DateGroup::Older;
}

std::string_view luciole::DateGroups::labelKey(DateGroup group) {
  constexpr std::string_view keys[]{"view.group.future",     "view.group.today",     "view.group.yesterday",
                                    "view.group.this-week",  "view.group.last-week", "view.group.this-month",
                                    "view.group.last-month", "view.group.older",     "view.group.unknown-date"};
  return keys[static_cast<std::size_t>(group)];
}
