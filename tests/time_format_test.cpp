#include "browser/entry_details.h"
#include "browser/time_format.h"
#include "test_check.h"

#include <cstdlib>
#include <glib.h>
#include <limits>
#include <memory>
#include <optional>
#include <print>
#include <stdexcept>
#include <string>

namespace {
  using luciole::DateFormat;
  using luciole::TimeFormat;
  using DateTime = std::unique_ptr<GDateTime, decltype(&g_date_time_unref)>;

  std::uint64_t local(int year, int month, int day, int hour = 0, int minute = 0, int second = 0) {
    const DateTime date(g_date_time_new_local(year, month, day, hour, minute, second), &g_date_time_unref);
    TEST_CHECK(date != nullptr);
    return static_cast<std::uint64_t>(g_date_time_to_unix(date.get()));
  }

  void testExactAndIso() {
    g_setenv("TZ", "UTC", true);
    const auto midnight = local(2026, 12, 4, 0, 5, 9);
    const auto morning = local(2026, 12, 4, 7, 15, 3);
    const auto noon = local(2026, 12, 4, 12, 0, 0);
    const auto evening = local(2026, 12, 3, 19, 34, 8);

    TEST_CHECK(luciole::formatExactTimestamp(midnight, TimeFormat::Hour24, false) == "2026-12-04 00:05");
    TEST_CHECK(luciole::formatExactTimestamp(midnight, TimeFormat::Hour24, true) == "2026-12-04 00:05:09");
    TEST_CHECK(luciole::formatExactTimestamp(midnight, TimeFormat::Hour12, false) == "2026-12-04 12:05 AM");
    TEST_CHECK(luciole::formatExactTimestamp(midnight, TimeFormat::Hour12, true) == "2026-12-04 12:05:09 AM");

    TEST_CHECK(luciole::formatExactTimestamp(morning, TimeFormat::Hour24, false) == "2026-12-04 07:15");
    TEST_CHECK(luciole::formatExactTimestamp(morning, TimeFormat::Hour12, false) == "2026-12-04 7:15 AM");

    TEST_CHECK(luciole::formatExactTimestamp(noon, TimeFormat::Hour24, false) == "2026-12-04 12:00");
    TEST_CHECK(luciole::formatExactTimestamp(noon, TimeFormat::Hour12, false) == "2026-12-04 12:00 PM");

    TEST_CHECK(luciole::formatExactTimestamp(evening, TimeFormat::Hour24, false) == "2026-12-03 19:34");
    TEST_CHECK(luciole::formatExactTimestamp(evening, TimeFormat::Hour24, true) == "2026-12-03 19:34:08");
    TEST_CHECK(luciole::formatExactTimestamp(evening, TimeFormat::Hour12, false) == "2026-12-03 7:34 PM");
    TEST_CHECK(luciole::formatExactTimestamp(evening, TimeFormat::Hour12, true) == "2026-12-03 7:34:08 PM");

    TEST_CHECK(luciole::formatFileTimestamp(evening, DateFormat::Iso, TimeFormat::Hour24) == "2026-12-03 19:34");
    TEST_CHECK(luciole::formatFileTimestamp(evening, DateFormat::Iso, TimeFormat::Hour12) == "2026-12-03 7:34 PM");
    TEST_CHECK(luciole::formatCompactDate(evening, DateFormat::Iso) == "2026-12-03");

    TEST_CHECK(luciole::formatExactTimestamp(std::nullopt) == "Unknown");
    TEST_CHECK(luciole::formatExactTimestamp(std::numeric_limits<std::uint64_t>::max()) == "Unknown");
    TEST_CHECK(luciole::formatFileTimestamp(std::nullopt, DateFormat::Relative) == "Unknown");
    TEST_CHECK(luciole::formatCompactDate(std::nullopt, DateFormat::Friendly) == "Unknown");
  }

  void testFriendly() {
    g_setenv("TZ", "UTC", true);
    const auto now = static_cast<std::int64_t>(local(2026, 12, 4, 5, 56));
    const auto today = local(2026, 12, 4, 5, 5);
    const auto yesterday = local(2026, 12, 3, 19, 34);
    const auto sameYear = local(2026, 11, 10, 7, 15);
    const auto priorYear = local(2025, 8, 9, 16, 43);
    const auto futureSameYear = local(2026, 12, 10, 14, 0);
    const auto futureNextYear = local(2027, 1, 5, 9, 30);

    TEST_CHECK(luciole::formatFileTimestamp(today, DateFormat::Friendly, TimeFormat::Hour24, now) == "Today, 05:05");
    TEST_CHECK(luciole::formatFileTimestamp(today, DateFormat::Friendly, TimeFormat::Hour12, now) == "Today, 5:05 AM");
    TEST_CHECK(
        luciole::formatFileTimestamp(yesterday, DateFormat::Friendly, TimeFormat::Hour24, now) == "Yesterday, 19:34"
    );
    TEST_CHECK(
        luciole::formatFileTimestamp(yesterday, DateFormat::Friendly, TimeFormat::Hour12, now) == "Yesterday, 7:34 PM"
    );
    TEST_CHECK(
        luciole::formatFileTimestamp(sameYear, DateFormat::Friendly, TimeFormat::Hour24, now) == "Nov 10, 07:15"
    );
    TEST_CHECK(
        luciole::formatFileTimestamp(sameYear, DateFormat::Friendly, TimeFormat::Hour12, now) == "Nov 10, 7:15 AM"
    );
    TEST_CHECK(luciole::formatFileTimestamp(priorYear, DateFormat::Friendly, TimeFormat::Hour24, now) == "Aug 9, 2025");
    TEST_CHECK(
        luciole::formatFileTimestamp(futureSameYear, DateFormat::Friendly, TimeFormat::Hour12, now) == "Dec 10, 2:00 PM"
    );
    TEST_CHECK(
        luciole::formatFileTimestamp(futureNextYear, DateFormat::Friendly, TimeFormat::Hour12, now) == "Jan 5, 2027"
    );

    TEST_CHECK(luciole::formatCompactDate(today, DateFormat::Friendly, now) == "Today");
    TEST_CHECK(luciole::formatCompactDate(yesterday, DateFormat::Friendly, now) == "Yesterday");
    TEST_CHECK(luciole::formatCompactDate(sameYear, DateFormat::Friendly, now) == "Nov 10");
    TEST_CHECK(luciole::formatCompactDate(priorYear, DateFormat::Friendly, now) == "Aug 9, 2025");
  }

  void testRelative() {
    g_setenv("TZ", "UTC", true);
    const auto now = static_cast<std::int64_t>(local(2026, 12, 4, 18, 0, 0));

    const auto rel = [now](std::int64_t seconds) {
      return luciole::formatFileTimestamp(
          static_cast<std::uint64_t>(seconds), DateFormat::Relative, TimeFormat::Hour24, now
      );
    };
    TEST_CHECK(rel(now) == "Just now");
    TEST_CHECK(rel(now - 59) == "Just now");
    TEST_CHECK(rel(now - 60) == "1 minute ago");
    TEST_CHECK(rel(now - 51 * 60) == "51 minutes ago");
    TEST_CHECK(rel(now - 3600) == "1 hour ago");
    TEST_CHECK(rel(now - 10 * 3600) == "10 hours ago");

    const auto yesterdayAfternoon = local(2026, 12, 3, 15, 0);
    TEST_CHECK(
        luciole::formatFileTimestamp(yesterdayAfternoon, DateFormat::Relative, TimeFormat::Hour24, now) == "Yesterday"
    );
    const auto threeDaysAgo = local(2026, 12, 1, 12, 0);
    TEST_CHECK(
        luciole::formatFileTimestamp(threeDaysAgo, DateFormat::Relative, TimeFormat::Hour24, now) == "3 days ago"
    );
    const auto oneWeekAgo = local(2026, 11, 26, 12, 0);
    TEST_CHECK(luciole::formatFileTimestamp(oneWeekAgo, DateFormat::Relative, TimeFormat::Hour24, now) == "1 week ago");
    const auto threeWeeksAgo = local(2026, 11, 10, 7, 15);
    TEST_CHECK(
        luciole::formatFileTimestamp(threeWeeksAgo, DateFormat::Relative, TimeFormat::Hour24, now) == "3 weeks ago"
    );
    const auto oneMonthAgo = local(2026, 11, 1, 12, 0);
    TEST_CHECK(
        luciole::formatFileTimestamp(oneMonthAgo, DateFormat::Relative, TimeFormat::Hour24, now) == "1 month ago"
    );
    const auto almostYearAgo = local(2025, 12, 10, 12, 0);
    TEST_CHECK(
        luciole::formatFileTimestamp(almostYearAgo, DateFormat::Relative, TimeFormat::Hour24, now) == "11 months ago"
    );
    const auto twoYearsAgo = local(2024, 3, 15, 10, 20);
    TEST_CHECK(
        luciole::formatFileTimestamp(twoYearsAgo, DateFormat::Relative, TimeFormat::Hour24, now) == "2 years ago"
    );

    const auto future = local(2026, 12, 10, 14, 0);
    TEST_CHECK(
        luciole::formatFileTimestamp(future, DateFormat::Relative, TimeFormat::Hour12, now) == "Dec 10, 2:00 PM"
    );
    TEST_CHECK(luciole::formatCompactDate(future, DateFormat::Relative, now) == "Dec 10");
    TEST_CHECK(luciole::formatCompactDate(threeDaysAgo, DateFormat::Relative, now) == "3 days ago");
  }

  void testDaylightSavingAndEntryColumns() {
    g_setenv("TZ", "Europe/Berlin", true);
    const auto dstMidnight = local(2026, 10, 25, 0, 30);
    const auto nextDay = static_cast<std::int64_t>(local(2026, 10, 26, 12, 0));
    TEST_CHECK(
        luciole::formatFileTimestamp(dstMidnight, DateFormat::Friendly, TimeFormat::Hour12, nextDay)
        == "Yesterday, 12:30 AM"
    );

    g_setenv("TZ", "UTC", true);
    luciole::DirectoryEntry entry{
        .id = 1,
        .place = luciole::Location::fromPath("/tmp/file.txt"),
        .name = "file.txt",
        .type = luciole::FileType::Regular,
        .size = 42,
        .modifiedSeconds = local(2026, 12, 3, 19, 34),
    };
    entry.details.accessedSeconds = local(2026, 12, 4, 7, 15);
    entry.details.createdSeconds = local(2026, 12, 1, 0, 5);
    entry.queriedDetails = luciole::EntryDetails::Accessed | luciole::EntryDetails::Created;
    TEST_CHECK(
        luciole::entryColumnText(entry, luciole::DetailsColumn::Modified, {}, DateFormat::Iso, TimeFormat::Hour12)
        == "2026-12-03 7:34 PM"
    );
    TEST_CHECK(
        luciole::entryColumnText(entry, luciole::DetailsColumn::Accessed, {}, DateFormat::Iso, TimeFormat::Hour12)
        == "2026-12-04 7:15 AM"
    );
    TEST_CHECK(
        luciole::entryColumnText(entry, luciole::DetailsColumn::Created, {}, DateFormat::Iso, TimeFormat::Hour12)
        == "2026-12-01 12:05 AM"
    );
  }
} // namespace

int main() {
  try {
    const char* original = std::getenv("TZ");
    const std::optional<std::string> saved = original ? std::optional(std::string(original)) : std::nullopt;
    testExactAndIso();
    testFriendly();
    testRelative();
    testDaylightSavingAndEntryColumns();
    if (saved) {
      g_setenv("TZ", saved->c_str(), true);
    } else {
      g_unsetenv("TZ");
    }
    std::println("time format checks passed");
    return 0;
  } catch (const std::exception& error) {
    std::println(stderr, "time format test: {}", error.what());
    return 1;
  }
}
