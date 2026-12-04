#include "browser/time_format.h"

#include "i18n/i18n.h"

#include <algorithm>
#include <array>
#include <format>
#include <glib.h>
#include <memory>
#include <string_view>

namespace {
  using DateTime = std::unique_ptr<GDateTime, decltype(&g_date_time_unref)>;

  constexpr std::array<std::string_view, 12> kMonthLabelKeys{"view.month.jan", "view.month.feb", "view.month.mar",
                                                             "view.month.apr", "view.month.may", "view.month.jun",
                                                             "view.month.jul", "view.month.aug", "view.month.sep",
                                                             "view.month.oct", "view.month.nov", "view.month.dec"};

  struct DayBounds {
    std::optional<std::int64_t> yesterday;
    std::optional<std::int64_t> today;
    std::optional<std::int64_t> tomorrow;
  };

  DateTime localDateTime(std::uint64_t seconds) {
    if (seconds > static_cast<std::uint64_t>(G_MAXINT64)) {
      return {nullptr, &g_date_time_unref};
    }
    return {g_date_time_new_from_unix_local(static_cast<gint64>(seconds)), &g_date_time_unref};
  }

  DayBounds localDayBounds(GDateTime* nowDate) {
    const DateTime today(
        g_date_time_new_local(
            g_date_time_get_year(nowDate), g_date_time_get_month(nowDate), g_date_time_get_day_of_month(nowDate), 0, 0,
            0
        ),
        &g_date_time_unref
    );
    if (!today) {
      return {};
    }
    const DateTime yesterday(g_date_time_add_days(today.get(), -1), &g_date_time_unref);
    const DateTime tomorrow(g_date_time_add_days(today.get(), 1), &g_date_time_unref);
    return {
        .yesterday = yesterday ? std::optional<std::int64_t>(g_date_time_to_unix(yesterday.get())) : std::nullopt,
        .today = g_date_time_to_unix(today.get()),
        .tomorrow = tomorrow ? std::optional<std::int64_t>(g_date_time_to_unix(tomorrow.get())) : std::nullopt,
    };
  }

  std::string formatClock(GDateTime* date, luciole::TimeFormat timeFormat, bool includeSeconds) {
    const int hour24 = g_date_time_get_hour(date);
    const int minute = g_date_time_get_minute(date);
    const int second = g_date_time_get_second(date);
    if (timeFormat == luciole::TimeFormat::Hour12) {
      const int hour12 = hour24 % 12 == 0 ? 12 : hour24 % 12;
      const auto time = includeSeconds ? std::format("{}:{:02d}:{:02d}", hour12, minute, second)
                                       : std::format("{}:{:02d}", hour12, minute);
      return i18n::tr(hour24 >= 12 ? "view.time.pm" : "view.time.am", "time", time);
    }
    if (includeSeconds) {
      return std::format("{:02d}:{:02d}:{:02d}", hour24, minute, second);
    }
    return std::format("{:02d}:{:02d}", hour24, minute);
  }

  std::string formatIsoDate(GDateTime* date) {
    return std::format(
        "{:04d}-{:02d}-{:02d}", g_date_time_get_year(date), g_date_time_get_month(date),
        g_date_time_get_day_of_month(date)
    );
  }

  std::string formatIsoDateTime(GDateTime* date, luciole::TimeFormat timeFormat, bool includeSeconds) {
    return std::format("{} {}", formatIsoDate(date), formatClock(date, timeFormat, includeSeconds));
  }

  std::string formatFriendly(
      GDateTime* date, GDateTime* nowDate, const DayBounds& bounds, luciole::TimeFormat timeFormat, bool includeTime
  ) {
    const std::int64_t value = g_date_time_to_unix(date);
    if (bounds.today && bounds.tomorrow && value >= *bounds.today && value < *bounds.tomorrow) {
      return includeTime ? i18n::tr("view.time.today", "time", formatClock(date, timeFormat, false))
                         : i18n::tr("view.time.today-only");
    }
    if (bounds.yesterday && bounds.today && value >= *bounds.yesterday && value < *bounds.today) {
      return includeTime ? i18n::tr("view.time.yesterday", "time", formatClock(date, timeFormat, false))
                         : i18n::tr("view.time.yesterday-only");
    }
    const int month = g_date_time_get_month(date);
    const int day = g_date_time_get_day_of_month(date);
    const int year = g_date_time_get_year(date);
    const auto monthLabel = i18n::tr(kMonthLabelKeys[static_cast<std::size_t>(month - 1)]);
    if (year == g_date_time_get_year(nowDate)) {
      if (includeTime) {
        return i18n::tr(
            "view.time.month-day-time", "month", monthLabel, "day", day, "time", formatClock(date, timeFormat, false)
        );
      }
      return i18n::tr("view.time.month-day", "month", monthLabel, "day", day);
    }
    return i18n::tr("view.time.month-day-year", "month", monthLabel, "day", day, "year", year);
  }

  std::string formatRelative(
      GDateTime* date, GDateTime* nowDate, std::int64_t nowSeconds, const DayBounds& bounds,
      luciole::TimeFormat timeFormat, bool includeTimeForFuture
  ) {
    const std::int64_t value = g_date_time_to_unix(date);
    if (value > nowSeconds) {
      return formatFriendly(date, nowDate, bounds, timeFormat, includeTimeForFuture);
    }
    constexpr std::int64_t kMinute = 60;
    constexpr std::int64_t kHour = 3600;
    constexpr std::int64_t kDay = 86400;
    constexpr std::int64_t kWeek = 7 * kDay;
    constexpr std::int64_t kMonth = 30 * kDay;
    constexpr std::int64_t kYear = 365 * kDay;
    const std::int64_t diff = nowSeconds - value;
    if (diff < kMinute) {
      return i18n::tr("view.time.just-now");
    }
    if (diff < kHour) {
      return i18n::trp("view.time.minutes-ago", diff / kMinute);
    }
    if (diff < kDay) {
      return i18n::trp("view.time.hours-ago", diff / kHour);
    }
    if (bounds.yesterday && bounds.today && value >= *bounds.yesterday && value < *bounds.today) {
      return i18n::tr("view.time.yesterday-only");
    }
    if (diff < kWeek) {
      return i18n::trp("view.time.days-ago", diff / kDay);
    }
    if (diff < kMonth) {
      return i18n::trp("view.time.weeks-ago", diff / kWeek);
    }
    if (diff < kYear) {
      return i18n::trp("view.time.months-ago", std::clamp<long>(diff / kMonth, 1, 11));
    }
    return i18n::trp("view.time.years-ago", diff / kYear);
  }

  std::string formatDate(
      std::optional<std::uint64_t> seconds, luciole::DateFormat dateFormat, luciole::TimeFormat timeFormat,
      bool includeTime, std::optional<std::int64_t> now
  ) {
    if (!seconds) {
      return i18n::tr("common.unknown");
    }
    const auto date = localDateTime(*seconds);
    if (!date) {
      return i18n::tr("common.unknown");
    }
    if (dateFormat != luciole::DateFormat::Iso) {
      const std::int64_t nowSeconds = now.value_or(g_get_real_time() / G_USEC_PER_SEC);
      const DateTime nowDate(g_date_time_new_from_unix_local(nowSeconds), &g_date_time_unref);
      if (nowDate) {
        const auto bounds = localDayBounds(nowDate.get());
        return dateFormat == luciole::DateFormat::Friendly
            ? formatFriendly(date.get(), nowDate.get(), bounds, timeFormat, includeTime)
            : formatRelative(date.get(), nowDate.get(), nowSeconds, bounds, timeFormat, includeTime);
      }
    }
    return includeTime ? formatIsoDateTime(date.get(), timeFormat, false) : formatIsoDate(date.get());
  }
} // namespace

std::string
luciole::formatExactTimestamp(std::optional<std::uint64_t> seconds, TimeFormat timeFormat, bool includeSeconds) {
  if (!seconds) {
    return i18n::tr("common.unknown");
  }
  const auto date = localDateTime(*seconds);
  if (!date) {
    return i18n::tr("common.unknown");
  }
  return formatIsoDateTime(date.get(), timeFormat, includeSeconds);
}

std::string luciole::formatFileTimestamp(
    std::optional<std::uint64_t> seconds, DateFormat dateFormat, TimeFormat timeFormat, std::optional<std::int64_t> now
) {
  return formatDate(seconds, dateFormat, timeFormat, true, now);
}

std::string luciole::formatCompactDate(
    std::optional<std::uint64_t> seconds, DateFormat dateFormat, std::optional<std::int64_t> now
) {
  return formatDate(seconds, dateFormat, TimeFormat::Hour24, false, now);
}
