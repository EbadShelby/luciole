#include "thumbnails/preview_highlight.h"

#include "fs/posix_fd.h"
#include "thumbnails/provider_process.h"

#include <charconv>
#include <chrono>
#include <optional>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
  constexpr std::size_t kOutputLimit = 128U * 1024U;
  constexpr auto kHighlightTimeout = std::chrono::seconds(2);

  std::optional<unsigned> nextStyleValue(std::string_view& params) {
    const auto separator = params.find(';');
    const auto code = params.substr(0, separator);
    unsigned value = 0;
    const auto [end, error] = std::from_chars(code.data(), code.data() + code.size(), value);
    if (error != std::errc{} || end != code.data() + code.size() || value > 255) {
      return std::nullopt;
    }
    params.remove_prefix(code.size() + (separator != std::string_view::npos));
    return value;
  }

  // Keep foreground colors alone. Every non-SGR byte must match the original excerpt.
  bool parseStyle(std::string_view params, std::optional<unsigned>& color) {
    if (params.empty()) {
      color.reset();
    }
    while (!params.empty()) {
      const auto value = nextStyleValue(params);
      if (!value) {
        return false;
      }
      if (*value == 0 || *value == 39) {
        color.reset();
      } else if (*value >= 30 && *value <= 37) {
        color = *value - 30;
      } else if (*value != 1 && *value != 3 && *value != 4 && *value != 22 && *value != 23 && *value != 24) {
        return false;
      }
    }
    return true;
  }

  std::vector<luciole::PreviewHighlightSpan> highlightSpans(std::string_view text, std::string_view output) {
    std::vector<luciole::PreviewHighlightSpan> spans;
    std::optional<unsigned> color;
    std::size_t offset = 0;
    while (!output.empty()) {
      if (output.starts_with("\x1b[")) {
        const auto end = output.find('m', 2);
        if (end == std::string_view::npos || !parseStyle(output.substr(2, end - 2), color)) {
          return {};
        }
        output.remove_prefix(end + 1);
        continue;
      }
      const auto chunk = output.substr(0, output.find('\x1b'));
      if (chunk.empty() || !text.substr(offset).starts_with(chunk)) {
        return {};
      }
      const auto end = offset + chunk.size();
      // Pango attribute boundaries must not split a UTF-8 code point.
      if (end < text.size() && (static_cast<unsigned char>(text[end]) & 0xC0U) == 0x80U) {
        return {};
      }
      if (color) {
        if (!spans.empty() && spans.back().end == offset && spans.back().color == *color) {
          spans.back().end = end;
        } else {
          spans.push_back({offset, end, *color});
        }
      }
      offset = end;
      output.remove_prefix(chunk.size());
    }
    if (offset != text.size()) {
      return {};
    }
    return spans;
  }
  std::string batOutput(std::vector<std::string> args, int input, GCancellable* cancellable) {
    const luciole::Fd output(::memfd_create("luciole-bat-output", MFD_CLOEXEC));
    if (!output.valid()
        || !luciole::runProviderProcess(
            std::move(args), input, cancellable, kOutputLimit, 0, output.get(), kHighlightTimeout
        )) {
      return {};
    }
    struct stat info{};
    if (::fstat(output.get(), &info) < 0 || info.st_size <= 0 || info.st_size > static_cast<off_t>(kOutputLimit)) {
      return {};
    }
    std::string result(static_cast<std::size_t>(info.st_size), '\0');
    if (::pread(output.get(), result.data(), result.size(), 0) != info.st_size) {
      return {};
    }
    return result;
  }

} // namespace

std::vector<luciole::PreviewHighlightSpan>
luciole::highlightPreview(std::string_view text, const std::string& filename, GCancellable* cancellable) {
  if (text.empty() || g_cancellable_is_cancelled(cancellable)) {
    return {};
  }
  const Fd input(::memfd_create("luciole-preview-text", MFD_CLOEXEC));
  if (!input.valid() || ::pwrite(input.get(), text.data(), text.size(), 0) != static_cast<ssize_t>(text.size())) {
    return {};
  }
  return highlightSpans(
      text,
      batOutput(
          {"bat", "--no-config", "--no-custom-assets", "--style=plain", "--color=always", "--paging=never",
           "--wrap=never", "--theme=ansi", "--file-name=" + filename, "--", "/proc/self/fd/3"},
          input.get(), cancellable
      )
  );
}
