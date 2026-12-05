#include "fs/removable_block_device.h"
#include "fs/system_mounts.h"

#include <array>
#include <gio/gunixmounts.h>
#include <map>
#include <memory>
#include <mntent.h>
#include <set>
#include <sys/stat.h>

namespace {
  // GUnixMountPoint omits fstab bind entries, and mountinfo cannot distinguish a whole-filesystem bind from its source.
  std::set<std::string> excludedTargets(const char* fstab) {
    std::set<std::string> paths;
    const std::unique_ptr<FILE, decltype(&endmntent)> file(setmntent(fstab, "re"), &endmntent);
    if (file) {
      struct mntent entry{};
      std::array<char, 65536> buffer{};
      while (getmntent_r(file.get(), &entry, buffer.data(), buffer.size())) {
        if (hasmntopt(&entry, "bind") || hasmntopt(&entry, "rbind") || hasmntopt(&entry, "x-gvfs-hide")) {
          std::string_view path(entry.mnt_dir);
          while (path.size() > 1 && path.ends_with('/')) {
            path.remove_suffix(1);
          }
          paths.emplace(path);
        }
      }
    }
    return paths;
  }

  bool shadowed(std::string_view path, std::size_t index, const std::map<std::string_view, std::size_t>& lastMount) {
    while (!path.empty()) {
      if (const auto found = lastMount.find(path); found != lastMount.end() && found->second > index) {
        return true;
      }
      if (path == "/") {
        break;
      }
      const auto slash = path.rfind('/');
      path = path.substr(0, slash == 0 ? 1 : slash);
    }
    return false;
  }

  bool removableSource(const std::string& source) {
    struct stat block{};
    return ::stat(source.c_str(), &block) == 0
        && S_ISBLK(block.st_mode)
        && luciole::removableBlockDevice(block.st_rdev);
  }
} // namespace

void luciole::annotateRemovableMounts(
    std::span<MountedFilesystem> mounted, const std::function<bool(const std::string&)>& probe, const char* fstab
) {
  const auto excluded = excludedTargets(fstab);
  std::map<std::string_view, std::size_t> lastMount;
  for (std::size_t i = 0; i < mounted.size(); ++i) {
    lastMount[mounted[i].path] = i;
  }
  std::map<std::string_view, bool> devices;
  std::set<std::string_view> represented;
  for (std::size_t i = 0; i < mounted.size(); ++i) {
    auto& entry = mounted[i];
    entry.removable = false;
    entry.removableFallback = false;
    if (!entry.path.starts_with('/')
        || !entry.source.starts_with("/dev/")
        || entry.bind
        || entry.type.empty()
        || networkFilesystemType(entry.type)
        || g_unix_is_system_fs_type(entry.type.c_str())
        || shadowed(entry.path, i, lastMount)) {
      continue;
    }
    if (g_unix_is_mount_path_system_internal(entry.path.c_str())) {
      represented.insert(entry.source);
      continue;
    }
    auto [device, inserted] = devices.try_emplace(entry.source);
    if (inserted) {
      device->second = probe ? probe(entry.source) : removableSource(entry.source);
    }
    entry.removable = device->second;
    entry.removableFallback =
        entry.removable && !excluded.contains(entry.path) && represented.insert(entry.source).second;
  }
}
