#include "fs/file_error.h"
#include "fs/file_query.h"
#include "fs/folder_item_count.h"
#include "fs/gio_interop.h"
#include "test_check.h"

#include <filesystem>
#include <fstream>
#include <print>
#include <sys/stat.h>

namespace {
  namespace fs = std::filesystem;
  using luciole::FileErrorKind;
  using luciole::FolderItemRules;

  luciole::DirectoryEntry entry(const fs::path& path) {
    luciole::DirectoryEntry result{
        .place = luciole::Location::fromPath(path.native()), .name = {}, .size = {}, .modifiedSeconds = {}
    };
    const auto facts = luciole::readFileDetails(result.location(), {});
    result.type = facts.type;
    result.setIdentity(facts.identity);
    return result;
  }

  std::uint64_t count(const fs::path& path, FolderItemRules rules = {}) {
    const auto result = luciole::countFolderItems(entry(path), rules, {});
    TEST_CHECK(!result.changed);
    return result.items;
  }

  std::optional<FileErrorKind> failure(const luciole::DirectoryEntry& folder, const luciole::CancelToken& token = {}) {
    try {
      (void)luciole::countFolderItems(folder, {}, token);
    } catch (const luciole::FileErrorException& error) {
      return error.error().kind;
    }
    return std::nullopt;
  }

  void countsWhatTheFolderDirectlyHolds(const fs::path& root) {
    fs::create_directory(root / "empty");
    TEST_CHECK(count(root / "empty") == 0);
    const auto tree = root / "tree";
    fs::create_directories(tree / "nested" / "deeper");
    std::ofstream(tree / "nested" / "inside.txt") << "x";
    std::ofstream(tree / "café-文.txt") << "abc";
    fs::create_symlink("missing", tree / "broken");
    fs::create_symlink(".", tree / "cycle");
    // Never opened: counting a FIFO by name can't block on a writer.
    TEST_CHECK(::mkfifo((tree / "pipe").c_str(), 0600) == 0);
    // nested, café-文.txt, broken, cycle and pipe; nothing below nested.
    TEST_CHECK(count(tree) == 5);
  }

  void countsOnlyWhatTheListingShows(const fs::path& root) {
    const auto folder = root / "visibility";
    fs::create_directories(folder / "backup-folder~");
    std::ofstream(folder / "notes.txt") << "x";
    std::ofstream(folder / "notes.txt~") << "x";
    std::ofstream(folder / ".dotfile") << "x";
    std::ofstream(folder / "listed-hidden") << "x";
    std::ofstream(folder / ".hidden") << "listed-hidden\n";
    // backup-folder~, notes.txt, notes.txt~, .dotfile, listed-hidden and .hidden.
    TEST_CHECK(count(folder) == 6);
    // Hidden off: dot names and the names .hidden lists go.
    TEST_CHECK(count(folder, {.hidden = false, .backups = true}) == 3);
    // Backups off: notes.txt~ goes; a folder with a trailing tilde is never a backup.
    TEST_CHECK(count(folder, {.hidden = true, .backups = false}) == 5);
    TEST_CHECK(count(folder, {.hidden = false, .backups = false}) == 2);
  }

  void refusesAFolderItCannotTrust(const fs::path& root) {
    const auto folder = root / "replaced";
    fs::create_directory(folder);
    const auto listed = entry(folder);
    // Moved away and made again at the same path: the old folder keeps its inode, so the new one differs.
    fs::rename(folder, root / "moved-away");
    fs::create_directory(folder);
    TEST_CHECK(failure(listed) == FileErrorKind::Changed);
    // Replaced by a link to the listed folder itself: never followed.
    fs::remove(folder);
    fs::create_symlink("moved-away", folder);
    TEST_CHECK(failure(listed).has_value());
    luciole::DirectoryEntry gone;
    gone.place = luciole::Location::fromPath((root / "gone").native());
    TEST_CHECK(failure(gone) == FileErrorKind::Missing);
    luciole::DirectoryEntry remote;
    remote.place = luciole::Location::fromUri("sftp://example.invalid/share");
    TEST_CHECK(failure(remote) == FileErrorKind::Unsupported);
  }

  void stopsWhenCancelled(const fs::path& root) {
    const luciole::CancelToken token;
    token.cancel();
    TEST_CHECK(failure(entry(root / "tree"), token) == FileErrorKind::Cancelled);
  }
} // namespace

int main() {
  const luciole::GString temporary(g_dir_make_tmp("luciole-folder-item-count-XXXXXX", nullptr));
  TEST_CHECK(temporary);
  const fs::path root(temporary.get());
  countsWhatTheFolderDirectlyHolds(root);
  countsOnlyWhatTheListingShows(root);
  refusesAFolderItCannotTrust(root);
  stopsWhenCancelled(root);
  fs::remove_all(root);
  std::println("folder_item_count_test passed");
  return 0;
}
