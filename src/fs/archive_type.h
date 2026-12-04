#pragma once

#include "fs/location.h"

#include <cstdint>
#include <filesystem>
#include <set>
#include <string_view>

namespace luciole {
  enum class ArchiveCompression { None, Gzip, Bzip2, Zstd, Xz };
  enum class ArchiveCompressionLevel : std::uint8_t { Fast, Balanced, Maximum };
  // Native outer-filter support; this never discovers or starts helper programs.
  bool archiveCompressionAvailable(ArchiveCompression compression);
  // A byte-split ZIP part named <name>.zip.NNN; only part 001 opens the set.
  std::optional<unsigned> splitZipPart(const Location& location);
  // mime is the provider's content type; empty when unknown.
  bool isSupportedArchive(const Location& location, std::string_view mime);
  // The decompressed name of a single compressed file such as dump.sql.gz; never a compressed TAR.
  std::optional<std::string> compressedFileName(const Location& location);
  std::string archiveFolderName(const Location& location);
  // A folder being created in `parent` cannot take a name that any lstat-visible non-directory already holds, so the
  // name steps past those; an existing directory is left to the transfer's own conflict gate.
  // `reserved` lists outputs already claimed by the same operation and receives the name that is returned.
  std::string uniqueOutputName(
      const std::filesystem::path& parent, const std::string& name, std::set<std::filesystem::path>* reserved = nullptr
  );
} // namespace luciole
