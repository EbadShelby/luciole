#include "fs/gio_interop.h"
#include "test_check.h"
#include "thumbnails/preview_service.h"
#include "ui/controls/file_preview_view.h"
#include "ui/controls/label.h"
#include "ui/palette_file.h"

#include <algorithm>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <pango/pango.h>
#include <thread>

namespace {
  void wait(auto predicate) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!predicate()) {
      while (g_main_context_iteration(nullptr, false)) {
      }
      TEST_CHECK(std::chrono::steady_clock::now() < deadline);
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }

  void finish(luciole::PreviewService& preview) {
    wait([&] { return !preview.busy(); });
  }

  luciole::DirectoryEntry entry(const std::filesystem::path& path, std::string_view mime = "text/plain") {
    return {
        .id = 1,
        .place = luciole::Location::fromPath(path.native()),
        .name = path.filename().native(),
        .type = luciole::FileType::Regular,
        .size = std::nullopt,
        .modifiedSeconds = std::nullopt,
        .contentType = mime,
    };
  }

  const Label* codeLabel(const Node& node) {
    if (const auto* label = dynamic_cast<const Label*>(&node); label && label->font().family == "monospace") {
      return label;
    }
    for (const auto& child : node.children()) {
      if (const auto* label = codeLabel(*child)) {
        return label;
      }
    }
    return nullptr;
  }
  void syntaxPreviewChecks(const std::filesystem::path& root) {
    const luciole::GString bat(g_find_program_in_path("bat"));
    const std::string source = "int main() {\n    return 42; // café <b>&</b>\n}";
    const auto code = root / "-sample café.cpp";
    const auto plain = root / "sample.txt";
    std::ofstream(code, std::ios::binary) << source;
    std::ofstream(plain, std::ios::binary) << source;

    luciole::ThumbnailService thumbnails;
    luciole::PreviewService preview(thumbnails);
    preview.show(entry(code, "text/x-c++src"), 512);
    finish(preview);
    TEST_CHECK(preview.snapshot().status == luciole::PreviewStatus::Ready && preview.snapshot().text == source);
    const auto highlights = preview.snapshot().highlights;
    if (bat) {
      TEST_CHECK(highlights && highlights->size() > 1);
      TEST_CHECK(
          source.substr(highlights->front().begin, highlights->front().end - highlights->front().begin) == "int"
      );
      TEST_CHECK(std::ranges::any_of(*highlights, [&](const auto& span) {
        return source.substr(span.begin, span.end - span.begin) == "// café <b>&</b>";
      }));
    } else {
      TEST_CHECK(!highlights);
    }

    const auto colored = preview.snapshot();
    preview.show(entry(plain), 512);
    finish(preview);
    TEST_CHECK(preview.snapshot().text == source && !preview.snapshot().highlights);

    luciole::FileIconCache icons;
    for (bool quick : {false, true}) {
      setPalette(luciole::defaultPalette(luciole::ColorScheme::Dark));
      FilePreviewView view(icons, quick, [] {}, [] {}, [] {}, [] {});
      view.sync(colored, 500, 550);
      const auto* label = codeLabel(view);
      TEST_CHECK(label != nullptr);
      if (highlights) {
        const auto dark = label->text();
        setPalette(luciole::defaultPalette(luciole::ColorScheme::Light));
        TEST_CHECK(label->text() != dark);
        char* parsed = nullptr;
        TEST_CHECK(label->text().starts_with("<span"));
        TEST_CHECK(pango_parse_markup(label->text().c_str(), -1, 0, nullptr, &parsed, nullptr, nullptr));
        const luciole::GString displayed(parsed);
        TEST_CHECK(source == displayed.get());
      } else {
        TEST_CHECK(label->text() == source);
      }
      view.sync(preview.snapshot(), 500, 550);
      TEST_CHECK(label->text() == source);
    }
  }
} // namespace

int main() {
  const luciole::GString directory(g_dir_make_tmp("luciole-preview-syntax-test-XXXXXX", nullptr));
  TEST_CHECK(directory != nullptr);
  const std::filesystem::path root(directory.get());
  syntaxPreviewChecks(root);
  std::filesystem::remove_all(root);
}
