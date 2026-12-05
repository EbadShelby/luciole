#include "fs/drive_monitor.h"

#include "fs/gio_interop.h"
#include "fs/gio_ptr.h"
#include "fs/location_mount.h"
#include "fs/system_mount_monitor.h"
#include "fs/system_mounts.h"
#include "i18n/i18n.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <format>
#include <fstream>
#include <gio/gio.h>
#include <gio/gunixmounts.h>
#include <map>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace {
  // Owned references to the GVolume or GMount behind one Drive, and the device holding it.
  struct Handle {
    luciole::GioPtr<GVolume> volume;
    luciole::GioPtr<GMount> mount;
    luciole::GioPtr<GDrive> device;
    std::optional<luciole::MountConfiguration> systemMount = std::nullopt;
  };

  std::string identifier(GVolume* volume) {
    // The block device comes first: UUIDs repeat across cloned disks and copies of one ISO image.
    for (const auto* kind :
         {G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE, G_VOLUME_IDENTIFIER_KIND_UUID, G_VOLUME_IDENTIFIER_KIND_NFS_MOUNT}) {
      if (const luciole::GString value(g_volume_get_identifier(volume, kind)); value) {
        return value.get();
      }
    }
    static const GQuark kFallbackIdQuark = g_quark_from_static_string("luciole-drive-fallback-id");
    static std::atomic<std::uint64_t> nextFallbackId{1};
    auto* id = static_cast<std::uint64_t*>(g_object_get_qdata(G_OBJECT(volume), kFallbackIdQuark));
    if (id == nullptr) {
      id = new std::uint64_t(nextFallbackId.fetch_add(1, std::memory_order_relaxed));
      g_object_set_qdata_full(
          G_OBJECT(volume), kFallbackIdQuark, id, +[](gpointer data) { delete static_cast<std::uint64_t*>(data); }
      );
    }
    return std::format("object:{}", *id);
  }

  std::string_view uriScheme(const luciole::Location& location) {
    const char* scheme = g_uri_peek_scheme(location.uri().c_str());
    return scheme != nullptr ? std::string_view(scheme) : std::string_view{};
  }

  bool removableDeviceScheme(std::string_view scheme) {
    return scheme == "mtp" || scheme == "gphoto2" || scheme == "afc" || scheme == "cdda" || scheme == "burn";
  }

  bool localNonNativeScheme(std::string_view scheme) {
    return removableDeviceScheme(scheme)
        || scheme == "archive"
        || scheme == "admin"
        || scheme == "computer"
        || scheme == "trash"
        || scheme == "recent"
        || scheme == "localtest";
  }

  bool isRemovableDrive(GDrive* drive) {
    if (drive == nullptr) {
      return false;
    }
    if (g_drive_is_removable(drive) != FALSE || g_drive_can_stop(drive) != FALSE) {
      return true;
    }
    const auto* iface = G_DRIVE_GET_IFACE(drive);
    return (iface->is_media_removable != nullptr && g_drive_is_media_removable(drive) != FALSE)
        || (iface->can_eject != nullptr && g_drive_can_eject(drive) != FALSE);
  }

  bool canEjectVolume(GVolume* volume) {
    return volume != nullptr && G_VOLUME_GET_IFACE(volume)->can_eject != nullptr && g_volume_can_eject(volume) != FALSE;
  }

  using Variant = std::unique_ptr<GVariant, decltype(&g_variant_unref)>;
  using Bytes = std::unique_ptr<GBytes, decltype(&g_bytes_unref)>;

  std::string_view trimWhitespace(std::string_view text) {
    while (!text.empty() && g_ascii_isspace(text.front()) != FALSE) {
      text.remove_prefix(1);
    }
    while (!text.empty() && g_ascii_isspace(text.back()) != FALSE) {
      text.remove_suffix(1);
    }
    return text;
  }

  std::string_view normalizeMountPath(std::string_view path) {
    while (path.size() > 1 && path.ends_with('/')) {
      path.remove_suffix(1);
    }
    return path;
  }

  bool containsAsciiCaseInsensitive(std::string_view haystack, std::string_view needle) {
    return !std::ranges::search(haystack, needle, [](char left, char right) {
              return g_ascii_tolower(left) == g_ascii_tolower(right);
            }).empty();
  }

  bool isBusyUnmountMessage(std::string_view message) {
    return containsAsciiCaseInsensitive(message, "target is busy")
        || containsAsciiCaseInsensitive(message, "device is busy")
        || containsAsciiCaseInsensitive(message, "mount point is busy")
        || containsAsciiCaseInsensitive(message, "resource busy");
  }

  bool isPrivilegeUnmountMessage(std::string_view message) {
    return containsAsciiCaseInsensitive(message, "must be superuser to unmount")
        || containsAsciiCaseInsensitive(message, "only root can")
        || containsAsciiCaseInsensitive(message, "operation permitted for root only")
        || containsAsciiCaseInsensitive(message, "permission denied")
        || containsAsciiCaseInsensitive(message, "error finding object for block device");
  }

  std::string bytesToTrimmedUtf8(GBytes* bytes) {
    if (bytes == nullptr) {
      return {};
    }
    gsize length = 0;
    const auto* raw = static_cast<const char*>(g_bytes_get_data(bytes, &length));
    if (raw == nullptr || length == 0) {
      return {};
    }
    const luciole::GString valid(g_utf8_make_valid(raw, static_cast<gssize>(length)));
    return std::string(trimWhitespace(valid ? std::string_view(valid.get()) : std::string_view{}));
  }

  // Matches a UDisks2 Filesystem object whose only active mount point is `targetPath`. Multi-mountpoint devices
  // (such as several mounted Btrfs subvolumes) are skipped so UDisks2 cannot unmount a different mount point.
  std::optional<std::string> findUdisksFilesystemObject(GVariant* managedObjects, std::string_view targetPath) {
    if (managedObjects == nullptr || !g_variant_is_of_type(managedObjects, G_VARIANT_TYPE("(a{oa{sa{sv}}})"))) {
      return std::nullopt;
    }
    const auto normalizedTarget = normalizeMountPath(targetPath);
    const Variant objects(g_variant_get_child_value(managedObjects, 0), g_variant_unref);
    GVariantIter iter{};
    g_variant_iter_init(&iter, objects.get());
    const char* objectPath = nullptr;
    GVariant* rawInterfaces = nullptr;
    std::string matched;
    while (g_variant_iter_next(&iter, "{&o@a{sa{sv}}}", &objectPath, &rawInterfaces) != FALSE) {
      const Variant interfaces(rawInterfaces, g_variant_unref);
      const Variant filesystem(
          g_variant_lookup_value(interfaces.get(), "org.freedesktop.UDisks2.Filesystem", G_VARIANT_TYPE("a{sv}")),
          g_variant_unref
      );
      if (!filesystem) {
        continue;
      }
      const Variant mountPoints(
          g_variant_lookup_value(filesystem.get(), "MountPoints", G_VARIANT_TYPE("aay")),
          g_variant_unref // check-i18n:ignore-line
      );
      if (!mountPoints || g_variant_n_children(mountPoints.get()) != 1) {
        continue;
      }
      const Variant entryPath(g_variant_get_child_value(mountPoints.get(), 0), g_variant_unref);
      gsize length = 0;
      const auto* bytes = static_cast<const char*>(g_variant_get_fixed_array(entryPath.get(), &length, sizeof(char)));
      if (bytes == nullptr) {
        continue;
      }
      std::string_view mounted(bytes, length);
      while (!mounted.empty() && mounted.back() == '\0') {
        mounted.remove_suffix(1);
      }
      if (normalizeMountPath(mounted) == normalizedTarget) {
        if (!matched.empty()) {
          return std::nullopt;
        }
        matched = objectPath;
      }
    }
    return matched.empty() ? std::nullopt : std::optional(std::move(matched));
  }

  // Strips everything up to the mount path so a volume label like "Target is Busy" cannot hijack classification.
  std::string_view diagnosticTail(std::string_view message, std::string_view mountPath) {
    const auto normalized = normalizeMountPath(mountPath);
    if (!normalized.empty()) {
      if (const auto pos = message.rfind(normalized); pos != std::string_view::npos) {
        return message.substr(pos + normalized.size());
      }
    }
    return message;
  }

  // Resolves umount from fixed root-owned system locations rather than the session PATH so pkexec cannot elevate
  // a user-shadowed wrapper.
  const char* trustedUmountPath() {
    static constexpr std::array<const char*, 5> kTrustedPaths{
        "/usr/bin/umount", "/bin/umount", "/usr/sbin/umount", "/sbin/umount", "/run/wrappers/bin/umount",
    };
    for (const auto* path : kTrustedPaths) {
      struct stat info{};
      if (::stat(path, &info) == 0 && S_ISREG(info.st_mode) && info.st_uid == 0 && ::access(path, X_OK) == 0) {
        return path;
      }
    }
    return nullptr;
  }

  luciole::GioPtr<GSubprocess> spawnWithCLocale(const char* const* argv, GCancellable* cancellable, GError** error) {
    const luciole::GioPtr<GSubprocessLauncher> launcher(g_subprocess_launcher_new(G_SUBPROCESS_FLAGS_STDERR_PIPE));
    g_subprocess_launcher_setenv(launcher.get(), "LC_ALL", "C", TRUE);
    luciole::GioPtr<GSubprocess> process(g_subprocess_launcher_spawnv(launcher.get(), argv, error));
    if (process) {
      g_signal_connect_object(
          cancellable, "cancelled",
          G_CALLBACK(+[](GCancellable*, GSubprocess* child) { g_subprocess_force_exit(child); }), process.get(),
          G_CONNECT_DEFAULT
      );
    }
    return process;
  }

  std::string errorText(GError* error) {
    const luciole::GErrorPtr owned(error);
    return owned ? owned->message : "";
  }

  std::string processName(int pid) {
    std::ifstream file(std::format("/proc/{}/comm", pid));
    std::string name;
    std::getline(file, name);
    return name.empty() ? i18n::tr("mounts.drive.process", "pid", pid) : name;
  }

  // The first name of a themed icon, without "-symbolic"; empty for other icons.
  std::string themedName(GIcon* icon) {
    if (icon == nullptr || !G_IS_THEMED_ICON(icon)) {
      return {};
    }
    const auto* const* names = g_themed_icon_get_names(G_THEMED_ICON(icon));
    if (names == nullptr || names[0] == nullptr) {
      return {};
    }
    std::string name(names[0]);
    constexpr std::string_view symbolic = "-symbolic";
    if (name.ends_with(symbolic)) {
      name.resize(name.size() - symbolic.size());
    }
    return name;
  }

  bool boundDirectory(GMount* mount) {
    const luciole::GioPtr<GFile> root(g_mount_get_root(mount));
    const luciole::GString path(g_file_get_path(root.get()));
    if (!path) {
      return false;
    }
    // These names also support the project's GLib 2.76 minimum.
    G_GNUC_BEGIN_IGNORE_DEPRECATIONS
    GUnixMountEntry* entry = g_unix_mount_at(path.get(), nullptr);
    const char* rootPath = entry ? g_unix_mount_get_root_path(entry) : nullptr;
    const char* options = entry ? g_unix_mount_get_options(entry) : nullptr;
    const bool result = rootPath && luciole::bindMount(rootPath, options ? options : "");
    if (entry) {
      g_unix_mount_free(entry);
    }
    G_GNUC_END_IGNORE_DEPRECATIONS
    return result;
  }
} // namespace

struct luciole::DriveMonitor::State : std::enable_shared_from_this<State> {
  struct RemoveRequest;
  // Null until start(): GIO starts the volume-monitor services synchronously.
  GioPtr<GVolumeMonitor> monitor;
  SystemMountMonitor systemMounts;
  std::vector<Drive> drives;
  std::map<std::string, Handle> handles;
  std::function<void()> changed;
  std::function<void()> usageChanged;
  std::set<std::string> usagePending;
  GioPtr<GCancellable> cancellable{g_cancellable_new()};

  // "/" leads the list as File System; GIO's volume monitor never reports it.
  void addRoot() {
    drives.push_back(
        {.key = "root",
         .label = i18n::tr("common.file-system"),
         .glyph = "database",
         .root = Location::fromPath("/"),
         .removal = luciole::DriveRemoval::None,
         .usage = std::nullopt,
         .iconName = {}}
    );
  }

  void add(Handle handle) {
    Drive drive;
    GMount* mount = handle.mount.get();
    if (handle.volume) {
      drive.key = "volume:" + identifier(handle.volume.get());
      const GString name(g_volume_get_name(handle.volume.get()));
      drive.label = name ? name.get() : i18n::tr("mounts.drive.volume-fallback");
      if (!mount) {
        handle.mount.reset(g_volume_get_mount(handle.volume.get()));
        mount = handle.mount.get();
      }
    } else {
      const GString name(g_mount_get_name(mount));
      drive.label = name ? name.get() : i18n::tr("mounts.drive.mount");
    }
    if (handle.volume) {
      handle.device.reset(g_volume_get_drive(handle.volume.get()));
    }
    GDrive* device = handle.device.get();
    if (mount) {
      const GioPtr<GFile> root(g_mount_get_root(mount));
      drive.root = locationFromFile(root.get());
      if (device && g_drive_can_stop(device) != FALSE) {
        drive.removal = DriveRemoval::PowerOff;
      } else if (g_mount_can_eject(mount) != FALSE) {
        drive.removal = DriveRemoval::Eject;
      } else if (g_mount_can_unmount(mount) != FALSE) {
        drive.removal = DriveRemoval::Unmount;
      }
      if (!handle.volume) {
        drive.key = "mount:" + drive.root->uri();
      }
    }
    const GString volumeClass(
        handle.volume ? g_volume_get_identifier(handle.volume.get(), G_VOLUME_IDENTIFIER_KIND_CLASS) : nullptr
    );
    const GString unixDevice(
        handle.volume ? g_volume_get_identifier(handle.volume.get(), G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE) : nullptr
    );
    const GString nfsMount(
        handle.volume ? g_volume_get_identifier(handle.volume.get(), G_VOLUME_IDENTIFIER_KIND_NFS_MOUNT) : nullptr
    );
    const std::string_view classValue = nfsMount ? std::string_view("network")
        : volumeClass                            ? std::string_view(volumeClass.get())
                                                 : std::string_view{};
    std::optional<Location> target = drive.root;
    if (!target && handle.volume) {
      if (const GioPtr<GFile> activation(g_volume_get_activation_root(handle.volume.get())); activation) {
        target = locationFromFile(activation.get());
      }
    }
    const auto nativePath = target && target->isNative() ? target->nativePath() : std::nullopt;
    const MountedFilesystem* mountedEntry =
        nativePath ? mountedFilesystemAt(*nativePath, systemMounts.mountedFilesystems()) : nullptr;
    const ConfiguredFilesystem* configuredEntry = !mountedEntry && device == nullptr
        ? configuredFilesystemFor(
              nativePath ? std::string_view(*nativePath) : std::string_view{},
              unixDevice ? std::string_view(unixDevice.get()) : std::string_view{}, drive.label,
              systemMounts.configuredFilesystems()
          )
        : nullptr;
    drive.kind = classifyDrive({
        .volumeClass = classValue,
        .uriScheme = target && !target->isNative() ? uriScheme(*target) : std::string_view{},
        .filesystemType = mountedEntry ? std::string_view(mountedEntry->type)
            : configuredEntry          ? std::string_view(configuredEntry->type)
                                       : std::string_view{},
        .deviceSource = mountedEntry ? std::string_view(mountedEntry->source)
            : unixDevice             ? std::string_view(unixDevice.get())
            : configuredEntry        ? std::string_view(configuredEntry->source)
                                     : std::string_view{},
        .hasDevice = device != nullptr,
        .removable = (mountedEntry && mountedEntry->removable)
            || isRemovableDrive(device)
            || canEjectVolume(handle.volume.get())
            || (mount != nullptr && g_mount_can_eject(mount) != FALSE),
    });
    const luciole::GioPtr<GIcon> icon(
        handle.volume ? g_volume_get_symbolic_icon(handle.volume.get())
                      : (mount ? g_mount_get_symbolic_icon(mount) : nullptr)
    );
    const auto iconName = themedName(icon.get());
    const auto kind = deviceGlyph(iconName);
    if (!kind.empty()) {
      drive.glyph = kind;
    } else if (drive.kind == DriveKind::Network) {
      drive.glyph = "server";
    } else if (drive.kind == DriveKind::Removable) {
      drive.glyph = "device-usb";
    } else {
      drive.glyph = "database";
    }
    if (kind.empty()) {
      drive.iconName = iconName;
    }
    handles.insert_or_assign(drive.key, std::move(handle));
    drives.push_back(std::move(drive));
  }

  void refresh() {
    auto previous = std::move(drives);
    drives.clear();
    handles.clear();
    addRoot();
    std::map<std::string, Handle> systemHandles;
    // A mount at a configured system mount path belongs to its system row, keyed by the target URI.
    const auto systemMountUri = [&](GMount* mount) -> std::optional<std::string> {
      const GioPtr<GFile> root(g_mount_get_root(mount));
      const auto location = locationFromFile(root.get());
      const bool owned = std::ranges::any_of(systemMounts.mounts(), [&](const SystemMount& candidate) {
        return Location::fromPath(candidate.configuration.path) == location;
      });
      return owned ? std::optional(location.uri()) : std::nullopt;
    };
    GList* volumes = g_volume_monitor_get_volumes(monitor.get());
    for (GList* item = volumes; item != nullptr; item = item->next) {
      GioPtr<GVolume> volume(G_VOLUME(item->data));
      GioPtr<GMount> mount(g_volume_get_mount(volume.get()));
      if (mount) {
        if (auto uri = systemMountUri(mount.get())) {
          systemHandles.emplace(
              std::move(*uri), Handle{.volume = std::move(volume), .mount = std::move(mount), .device = nullptr}
          );
        } else if (!boundDirectory(mount.get())) {
          add({.volume = std::move(volume), .mount = std::move(mount), .device = nullptr});
        }
        continue;
      }
      const GString device(g_volume_get_identifier(volume.get(), G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE));
      const GString nfsMount(g_volume_get_identifier(volume.get(), G_VOLUME_IDENTIFIER_KIND_NFS_MOUNT));
      const GioPtr<GFile> activation(g_volume_get_activation_root(volume.get()));
      const GioPtr<GDrive> volumeDrive(g_volume_get_drive(volume.get()));
      // Unmounted GVfs fstab network volumes and GLib Unix nfs4 volumes expose no path or device identifier,
      // only their display label; GLib Unix nfs volumes report their source under NFS_MOUNT.
      const auto matchesConfiguredSource = [&](const char* source) {
        return source != nullptr && std::ranges::any_of(systemMounts.mounts(), [&](const auto& candidate) {
                 return sameMountSource(candidate.configuration.source, source);
               });
      };
      const bool matchesSource = matchesConfiguredSource(device.get()) || matchesConfiguredSource(nfsMount.get());
      const GString name(g_volume_get_name(volume.get()));
      const bool matchesUnmountedNetwork = !activation
          && !volumeDrive
          && !device
          && !nfsMount
          && name
          && std::ranges::any_of(
              systemMounts.mounts(), [&](const auto& candidate) { return candidate.label == name.get(); }
          )
          && !std::ranges::any_of(systemMounts.configuredFilesystems(), [&](const auto& entry) {
               return entry.label == name.get() && !networkMountType(entry.type);
             });
      if (matchesSource || matchesUnmountedNetwork) {
        continue;
      }
      add({.volume = std::move(volume), .mount = nullptr, .device = nullptr});
    }
    g_list_free(volumes);
    GList* mounts = g_volume_monitor_get_mounts(monitor.get());
    for (GList* item = mounts; item != nullptr; item = item->next) {
      GioPtr<GMount> mount(G_MOUNT(item->data));
      const GioPtr<GVolume> volume(g_mount_get_volume(mount.get()));
      if (!volume && g_mount_is_shadowed(mount.get()) == FALSE) {
        if (auto uri = systemMountUri(mount.get())) {
          systemHandles.emplace(
              std::move(*uri), Handle{.volume = nullptr, .mount = std::move(mount), .device = nullptr}
          );
          continue;
        }
        if (!boundDirectory(mount.get())) {
          add({.volume = nullptr, .mount = std::move(mount), .device = nullptr});
        }
      }
    }
    g_list_free(mounts);
    for (const auto& mount : systemMounts.mounts()) {
      if (!mount.visible) {
        continue;
      }
      const auto target = Location::fromPath(mount.configuration.path);
      auto key = "system-mount:" + target.uri();
      Handle handle{.volume = nullptr, .mount = nullptr, .device = nullptr, .systemMount = mount.configuration};
      if (const auto found = systemHandles.find(target.uri()); found != systemHandles.end()) {
        handle.volume = std::move(found->second.volume);
        handle.mount = std::move(found->second.mount);
      }
      const bool removable = !mount.configuration.automount
          && mount.state == SystemMountState::Mounted
          && handle.mount
          && g_mount_can_unmount(handle.mount.get());
      handles.emplace(key, std::move(handle));
      drives.push_back(
          {.key = std::move(key),
           .label = mount.label,
           .glyph = "server",
           .root = mount.state == SystemMountState::Mounted ? std::optional(target) : std::nullopt,
           .removal = removable ? DriveRemoval::Unmount : DriveRemoval::None,
           .usage = std::nullopt,
           .activation = mount.configuration.automount ? std::optional(target) : std::nullopt,
           .iconName = {},
           .kind = DriveKind::Network}
      );
    }
    mergeRemovableMounts(drives, systemMounts.mountedFilesystems(), systemMounts.configuredFilesystems());
    // Group Local -> Removable -> Network, keeping surviving rows in their prior order within each section; root stays
    // first. Each prior slot matches once so duplicate keys (cloned UUIDs) keep their interleaved order.
    struct RankedDrive {
      Drive drive;
      std::uint8_t kind = 0;
      std::size_t prior = 0;
    };
    std::vector<std::uint8_t> matched(previous.size(), 0);
    std::vector<RankedDrive> ranked;
    ranked.reserve(drives.size());
    for (auto& drive : drives) {
      std::size_t prior = previous.size();
      for (std::size_t i = 0; i < previous.size(); ++i) {
        if (matched[i] == 0 && previous[i].key == drive.key && previous[i].kind == drive.kind) {
          matched[i] = 1;
          prior = i;
          break;
        }
      }
      const auto kind = static_cast<std::uint8_t>(drive.kind);
      ranked.push_back({.drive = std::move(drive), .kind = kind, .prior = prior});
    }
    std::ranges::stable_sort(ranked, {}, [](const RankedDrive& entry) { return std::pair{entry.kind, entry.prior}; });
    drives.clear();
    for (auto& entry : ranked) {
      drives.push_back(std::move(entry.drive));
    }
    // Keep the last known usage until the next query answers, so bars do not flicker on rebuilds.
    for (auto& drive : drives) {
      if (!drive.root) {
        continue;
      }
      const auto old = std::ranges::find_if(previous, [&](const Drive& prior) {
        return prior.key == drive.key && prior.root == drive.root;
      });
      if (old != previous.end()) {
        drive.usage = old->usage;
      }
    }
    if (drives != previous && changed) {
      changed();
    }
  }
};

luciole::DriveMonitor::DriveMonitor() : m_state(std::make_shared<State>()) {
  // The volume monitor used to initialize GIO's process-global mount cache here, before any worker filesystem
  // query; GIO races when concurrent first queries build it. Keep that serialized first query on this thread.
  const GioPtr<GFile> root(g_file_new_for_path("/"));
  const GioPtr<GFileInfo> info(
      g_file_query_filesystem_info(root.get(), G_FILE_ATTRIBUTE_FILESYSTEM_READONLY, nullptr, nullptr)
  );
  m_state->addRoot();
}

luciole::DriveMonitor::~DriveMonitor() {
  if (m_state->cancellable) {
    g_cancellable_cancel(m_state->cancellable.get());
  }
  if (m_state->monitor) {
    g_signal_handlers_disconnect_by_data(m_state->monitor.get(), m_state.get());
  }
  m_state->changed = {};
  m_state->usageChanged = {};
}

void luciole::DriveMonitor::start() {
  if (m_state->monitor) {
    return;
  }
  m_state->monitor.reset(g_volume_monitor_get());
  for (const auto* signal :
       {"volume-added", "volume-removed", "volume-changed", "mount-added", "mount-removed", "mount-changed",
        "drive-changed"}) {
    g_signal_connect_swapped(
        m_state->monitor.get(), signal, G_CALLBACK(+[](gpointer data) { static_cast<State*>(data)->refresh(); }),
        m_state.get()
    );
  }
  m_state->refresh();
  m_state->systemMounts.start([weak = std::weak_ptr(m_state)] {
    if (const auto state = weak.lock()) {
      state->refresh();
    }
  });
}

const std::vector<luciole::Drive>& luciole::DriveMonitor::drives() const { return m_state->drives; }

const luciole::Drive* luciole::DriveMonitor::find(const std::string& key) const {
  for (const auto& drive : m_state->drives) {
    if (drive.key == key) {
      return &drive;
    }
  }
  return nullptr;
}

void luciole::DriveMonitor::setChangedCallback(std::function<void()> callback) {
  m_state->changed = std::move(callback);
}

void luciole::DriveMonitor::setUsageChangedCallback(std::function<void()> callback) {
  m_state->usageChanged = std::move(callback);
}

void luciole::DriveMonitor::refreshUsage() {
  struct Request {
    std::weak_ptr<State> state;
    std::string key;
    Location root;
  };
  const auto finished = [](GObject* source, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<Request> request(static_cast<Request*>(data));
    GError* error = nullptr;
    const GioPtr<GFileInfo> info(g_file_query_filesystem_info_finish(G_FILE(source), result, &error));
    (void)errorText(error);
    const auto state = request->state.lock();
    if (!state) {
      return;
    }
    state->usagePending.erase(request->key);
    std::optional<DriveUsage> usage;
    if (info) {
      const auto size = infoUint64(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_SIZE);
      auto used = infoUint64(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_USED);
      if (const auto free = infoUint64(info.get(), G_FILE_ATTRIBUTE_FILESYSTEM_FREE);
          !used && size && free && *free <= *size) {
        used = *size - *free;
      }
      if (size && *size > 0 && used) {
        usage = DriveUsage{.used = std::min(*used, *size), .size = *size};
      }
    }
    const auto drive = std::ranges::find_if(state->drives, [&](const Drive& candidate) {
      return candidate.key == request->key && candidate.root == request->root;
    });
    if (drive == state->drives.end() || drive->usage == usage) {
      return;
    }
    drive->usage = usage;
    if (state->usageChanged) {
      state->usageChanged();
    }
  };
  for (const auto& drive : m_state->drives) {
    if (drive.activation || !drive.root || !m_state->usagePending.insert(drive.key).second) {
      continue;
    }
    g_file_query_filesystem_info_async(
        gioFile(*drive.root).get(),
        G_FILE_ATTRIBUTE_FILESYSTEM_SIZE "," G_FILE_ATTRIBUTE_FILESYSTEM_USED "," G_FILE_ATTRIBUTE_FILESYSTEM_FREE,
        G_PRIORITY_DEFAULT, nullptr, finished, new Request{m_state, drive.key, *drive.root}
    );
  }
}

void luciole::DriveMonitor::mount(
    const std::string& key, LocationMount& request, std::function<void(std::expected<Location, FileError>)> done
) {
  request.cancel();
  const auto* drive = find(key);
  if (drive != nullptr && drive->activation) {
    done(*drive->activation);
    return;
  }
  if (drive != nullptr && drive->root) {
    done(*drive->root);
    return;
  }
  const auto handle = m_state->handles.find(key);
  if (drive == nullptr || handle == m_state->handles.end() || (!handle->second.systemMount && !handle->second.volume)) {
    done(std::unexpected(FileError{FileErrorKind::Unavailable, i18n::tr("mounts.drive.unavailable")}));
    return;
  }
  if (handle->second.systemMount) {
    request.startFstabMount(Location::fromPath(handle->second.systemMount->path), std::move(done));
  } else {
    request.startVolume(handle->second.volume.get(), std::move(done));
  }
}

// Asynchronous state machine for DriveMonitor::remove: runs GIO first, and on an unprivileged local unmount
// permission failure escalates through UDisks2 (when a single-mountpoint block filesystem matches) or pkexec.
struct luciole::DriveMonitor::State::RemoveRequest {
  std::weak_ptr<State> state;
  std::function<void(DriveRemoveResult)> done;
  DriveRemoval removal = DriveRemoval::None;
  std::string mountPath;
  bool hasBlockVolume = false;
  GioPtr<GMountOperation> operation;
  GioPtr<GCancellable> cancellable;
  std::string initialError;
  DriveRemoveResult result;

  void complete() {
    if (!state.expired()) {
      done(std::move(result));
    }
  }

  void cancel() {
    result.cancelled = true;
    complete();
  }

  void failBusy() {
    result.busy = true;
    result.error = i18n::tr("mounts.drive.in-use");
    complete();
  }

  bool isCancelled(const GError* error) const {
    return g_cancellable_is_cancelled(cancellable.get()) != FALSE
        || (error != nullptr && g_error_matches(error, G_IO_ERROR, G_IO_ERROR_CANCELLED) != FALSE);
  }

  static void startPkexec(std::unique_ptr<RemoveRequest> request) {
    const char* umountPath = trustedUmountPath();
    if (umountPath == nullptr) {
      request->result.error = request->initialError;
      request->complete();
      return;
    }
    const std::array<const char*, 6> argv{"pkexec", "--disable-internal-agent", umountPath,
                                          "--",     request->mountPath.c_str(), nullptr};
    GError* error = nullptr;
    auto* cancellable = request->cancellable.get();
    const GioPtr<GSubprocess> process = spawnWithCLocale(argv.data(), cancellable, &error);
    const GErrorPtr owned(error);
    if (!process) {
      request->result.error = !request->initialError.empty()
          ? request->initialError
          : (owned && owned->message != nullptr ? owned->message : i18n::tr("mounts.auth.request-failed"));
      request->complete();
      return;
    }
    g_subprocess_communicate_async(process.get(), nullptr, cancellable, onPkexecFinished, request.release());
  }

  static void onPkexecFinished(GObject* source, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<RemoveRequest> request(static_cast<RemoveRequest*>(data));
    GBytes* rawStderr = nullptr;
    GError* error = nullptr;
    const bool completed = g_subprocess_communicate_finish(G_SUBPROCESS(source), result, nullptr, &rawStderr, &error);
    const Bytes stderrBytes(rawStderr, g_bytes_unref);
    const GErrorPtr owned(error);
    if (request->state.expired()) {
      return;
    }
    if (request->isCancelled(owned.get())) {
      request->cancel();
      return;
    }
    auto* subprocess = G_SUBPROCESS(source);
    if (completed && g_subprocess_get_successful(subprocess) != FALSE) {
      request->complete();
      return;
    }
    const auto stderrText = bytesToTrimmedUtf8(stderrBytes.get());
    if (completed && g_subprocess_get_if_exited(subprocess) != FALSE) {
      const int exitStatus = g_subprocess_get_exit_status(subprocess);
      // pkexec exits with 126 on prompt dismissal, while util-linux 2.41+ also uses 126 when a mount helper fails.
      if (exitStatus == 126 && (stderrText.empty() || containsAsciiCaseInsensitive(stderrText, "request dismissed"))) {
        request->cancel();
        return;
      }
      if (isBusyUnmountMessage(diagnosticTail(stderrText, request->mountPath))) {
        request->failBusy();
        return;
      }
      if (!stderrText.empty()) {
        request->result.error = stderrText;
      } else if (exitStatus == 127) {
        request->result.error = i18n::tr("mounts.auth.failed");
      } else {
        request->result.error = request->initialError;
      }
      request->complete();
      return;
    }
    request->result.error = !stderrText.empty()
        ? stderrText
        : (owned && owned->message != nullptr ? owned->message : request->initialError);
    request->complete();
  }

  static void onUdisksUnmountFinished(GObject* source, GAsyncResult* result, gpointer data) {
    const std::unique_ptr<RemoveRequest> request(static_cast<RemoveRequest*>(data));
    GError* error = nullptr;
    const Variant reply(g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error), g_variant_unref);
    const GErrorPtr owned(error);
    if (request->state.expired()) {
      return;
    }
    if (!owned) {
      request->complete();
      return;
    }
    if (request->isCancelled(owned.get())) {
      request->cancel();
      return;
    }
    const GString remote(g_dbus_error_get_remote_error(owned.get()));
    const std::string_view remoteName = remote ? std::string_view(remote.get()) : std::string_view{};
    if (remoteName == "org.freedesktop.UDisks2.Error.NotAuthorizedDismissed"
        || remoteName == "org.freedesktop.UDisks2.Error.Cancelled") {
      request->cancel();
      return;
    }
    if (remoteName == "org.freedesktop.UDisks2.Error.DeviceBusy") {
      request->failBusy();
      return;
    }
    if (remoteName == "org.freedesktop.UDisks2.Error.NotMounted") {
      request->complete();
      return;
    }
    g_dbus_error_strip_remote_error(owned.get());
    const auto message = trimWhitespace(owned->message != nullptr ? owned->message : "");
    request->result.error = message.empty() ? request->initialError : std::string(message);
    request->complete();
  }

  static void onManagedObjectsReady(GObject* source, GAsyncResult* result, gpointer data) {
    std::unique_ptr<RemoveRequest> request(static_cast<RemoveRequest*>(data));
    GError* error = nullptr;
    const Variant reply(g_dbus_connection_call_finish(G_DBUS_CONNECTION(source), result, &error), g_variant_unref);
    const GErrorPtr owned(error);
    if (request->state.expired()) {
      return;
    }
    if (request->isCancelled(owned.get())) {
      request->cancel();
      return;
    }
    const auto objectPath = reply ? findUdisksFilesystemObject(reply.get(), request->mountPath) : std::nullopt;
    if (!objectPath) {
      startPkexec(std::move(request));
      return;
    }
    GVariantBuilder options{};
    g_variant_builder_init(&options, G_VARIANT_TYPE("a{sv}"));
    g_variant_builder_add(&options, "{sv}", "auth.no_user_interaction", g_variant_new_boolean(FALSE));
    auto* bus = G_DBUS_CONNECTION(source);
    auto* cancellable = request->cancellable.get();
    g_dbus_connection_call(
        bus, "org.freedesktop.UDisks2", objectPath->c_str(), "org.freedesktop.UDisks2.Filesystem",
        "Unmount", // check-i18n:ignore-line
        g_variant_new("(a{sv})", &options), G_VARIANT_TYPE_UNIT, G_DBUS_CALL_FLAGS_ALLOW_INTERACTIVE_AUTHORIZATION,
        G_MAXINT, cancellable, onUdisksUnmountFinished, request.release()
    );
  }

  static void onSystemBusReady(GObject*, GAsyncResult* result, gpointer data) {
    std::unique_ptr<RemoveRequest> request(static_cast<RemoveRequest*>(data));
    GError* error = nullptr;
    const GioPtr<GDBusConnection> bus(g_bus_get_finish(result, &error));
    const GErrorPtr owned(error);
    if (request->state.expired()) {
      return;
    }
    if (request->isCancelled(owned.get())) {
      request->cancel();
      return;
    }
    if (!bus) {
      startPkexec(std::move(request));
      return;
    }
    auto* cancellable = request->cancellable.get();
    g_dbus_connection_call(
        bus.get(), "org.freedesktop.UDisks2", "/org/freedesktop/UDisks2", "org.freedesktop.DBus.ObjectManager",
        "GetManagedObjects", nullptr, G_VARIANT_TYPE("(a{oa{sa{sv}}})"), G_DBUS_CALL_FLAGS_NONE, -1,
        cancellable, // check-i18n:ignore-line
        onManagedObjectsReady, request.release()
    );
  }

  static void startPrivileged(std::unique_ptr<RemoveRequest> request) {
    auto* cancellable = request->cancellable.get();
    g_bus_get(G_BUS_TYPE_SYSTEM, cancellable, onSystemBusReady, request.release());
  }

  static void onLocaleProbeFinished(GObject* source, GAsyncResult* result, gpointer data) {
    std::unique_ptr<RemoveRequest> request(static_cast<RemoveRequest*>(data));
    GBytes* rawStderr = nullptr;
    GError* error = nullptr;
    const bool completed = g_subprocess_communicate_finish(G_SUBPROCESS(source), result, nullptr, &rawStderr, &error);
    const Bytes stderrBytes(rawStderr, g_bytes_unref);
    const GErrorPtr owned(error);
    if (request->state.expired()) {
      return;
    }
    if (request->isCancelled(owned.get())) {
      request->cancel();
      return;
    }
    if (completed && g_subprocess_get_successful(G_SUBPROCESS(source)) != FALSE) {
      request->complete();
      return;
    }
    const auto stderrText = bytesToTrimmedUtf8(stderrBytes.get());
    const auto detail = diagnosticTail(stderrText, request->mountPath);
    if (isBusyUnmountMessage(detail)) {
      request->failBusy();
      return;
    }
    if (isPrivilegeUnmountMessage(detail)) {
      startPrivileged(std::move(request));
      return;
    }
    request->result.error = request->initialError;
    request->complete();
  }

  // Re-runs unprivileged umount under LC_ALL=C when GIO surfaced a localized umount error, so non-English
  // sessions still distinguish permission errors from busy targets before requesting authorization.
  static void startLocaleProbe(std::unique_ptr<RemoveRequest> request) {
    const char* umountPath = trustedUmountPath();
    if (umountPath == nullptr) {
      request->result.error = request->initialError;
      request->complete();
      return;
    }
    const std::array<const char*, 4> argv{umountPath, "--", request->mountPath.c_str(), nullptr};
    GError* error = nullptr;
    auto* cancellable = request->cancellable.get();
    const GioPtr<GSubprocess> process = spawnWithCLocale(argv.data(), cancellable, &error);
    const GErrorPtr owned(error);
    if (!process) {
      request->result.error = request->initialError;
      request->complete();
      return;
    }
    g_subprocess_communicate_async(process.get(), nullptr, cancellable, onLocaleProbeFinished, request.release());
  }

  static void onGioFinished(GObject* source, GAsyncResult* result, gpointer data) {
    std::unique_ptr<RemoveRequest> request(static_cast<RemoveRequest*>(data));
    g_signal_handlers_disconnect_by_data(request->operation.get(), request.get());
    GError* error = nullptr;
    switch (request->removal) {
    case DriveRemoval::PowerOff:
      (void)g_drive_stop_finish(G_DRIVE(source), result, &error);
      break;
    case DriveRemoval::Eject:
      (void)g_mount_eject_with_operation_finish(G_MOUNT(source), result, &error);
      break;
    case DriveRemoval::Unmount:
    case DriveRemoval::None:
      (void)g_mount_unmount_with_operation_finish(G_MOUNT(source), result, &error);
      break;
    }
    const GErrorPtr owned(error);
    const auto state = request->state.lock();
    if (!state) {
      return;
    }
    if (!owned) {
      request->complete();
      return;
    }
    if (request->result.busy || g_error_matches(owned.get(), G_IO_ERROR, G_IO_ERROR_BUSY)) {
      request->failBusy();
      return;
    }
    if (g_error_matches(owned.get(), G_IO_ERROR, G_IO_ERROR_CANCELLED)
        || g_error_matches(owned.get(), G_IO_ERROR, G_IO_ERROR_FAILED_HANDLED)) {
      request->cancel();
      return;
    }
    auto message = std::string(trimWhitespace(owned->message != nullptr ? owned->message : ""));
    const auto detail = diagnosticTail(message, request->mountPath);
    if (isBusyUnmountMessage(detail)) {
      request->failBusy();
      return;
    }
    request->initialError = message;
    const bool canFallback = request->removal == DriveRemoval::Unmount
        && !request->mountPath.empty()
        && owned->domain == G_IO_ERROR
        && (owned->code == G_IO_ERROR_FAILED
            || (owned->code == G_IO_ERROR_PERMISSION_DENIED && !request->hasBlockVolume));
    if (canFallback) {
      if ((owned->code == G_IO_ERROR_PERMISSION_DENIED && !request->hasBlockVolume)
          || isPrivilegeUnmountMessage(detail)) {
        startPrivileged(std::move(request));
        return;
      }
      if (!request->hasBlockVolume
          && owned->code == G_IO_ERROR_FAILED
          && mountedFilesystemAt(request->mountPath, state->systemMounts.mountedFilesystems()) != nullptr) {
        startLocaleProbe(std::move(request));
        return;
      }
    }
    request->result.error = std::move(message);
    request->complete();
  }
};

void luciole::DriveMonitor::remove(const std::string& key, std::function<void(DriveRemoveResult)> done) {
  const auto* drive = find(key);
  const auto handle = m_state->handles.find(key);
  if (drive == nullptr
      || handle == m_state->handles.end()
      || !handle->second.mount
      || drive->removal == DriveRemoval::None
      || (drive->removal == DriveRemoval::PowerOff && !handle->second.device)) {
    done({.error = i18n::tr("mounts.drive.not-removable"), .busy = false, .cancelled = false, .blockers = {}});
    return;
  }
  const auto nativePath = drive->root && drive->root->isNative() ? drive->root->nativePath() : std::nullopt;
  const GString unixDevice(
      handle->second.volume ? g_volume_get_identifier(handle->second.volume.get(), G_VOLUME_IDENTIFIER_KIND_UNIX_DEVICE)
                            : nullptr
  );
  const std::string_view mountType = G_OBJECT_TYPE_NAME(handle->second.mount.get());
  const bool hasBlockVolume = handle->second.volume
      && !handle->second.systemMount
      && unixDevice
      && mountType != "GUnixMount"; // check-i18n:ignore-line

  auto request = std::make_unique<State::RemoveRequest>(State::RemoveRequest{
      .state = m_state,
      .done = std::move(done),
      .removal = drive->removal,
      .mountPath = nativePath.value_or(std::string{}),
      .hasBlockVolume = hasBlockVolume,
      .operation = GioPtr<GMountOperation>(g_mount_operation_new()),
      .cancellable = GioPtr<GCancellable>(G_CANCELLABLE(g_object_ref(m_state->cancellable.get()))),
      .initialError = {},
      .result = {}
  });
  // Files are open on the drive: record who holds them and give up rather than wait or force.
  const auto busy = +[](GMountOperation* operation, const char*, GArray* processes, const char**, gpointer data) {
    auto& result = static_cast<State::RemoveRequest*>(data)->result;
    result.busy = true;
    result.blockers.clear();
    for (guint i = 0; i < processes->len; ++i) {
      const int pid = g_array_index(processes, GPid, i);
      result.blockers.push_back({.pid = pid, .name = processName(pid)});
    }
    g_mount_operation_reply(operation, G_MOUNT_OPERATION_ABORTED);
  };
  auto* operation = request->operation.get();
  auto* cancellable = request->cancellable.get();
  g_signal_connect(operation, "show-processes", G_CALLBACK(busy), request.get());
  switch (drive->removal) {
  case DriveRemoval::PowerOff:
    g_drive_stop(
        handle->second.device.get(), G_MOUNT_UNMOUNT_NONE, operation, cancellable, State::RemoveRequest::onGioFinished,
        request.release()
    );
    break;
  case DriveRemoval::Eject:
    g_mount_eject_with_operation(
        handle->second.mount.get(), G_MOUNT_UNMOUNT_NONE, operation, cancellable, State::RemoveRequest::onGioFinished,
        request.release()
    );
    break;
  case DriveRemoval::Unmount:
  case DriveRemoval::None:
    g_mount_unmount_with_operation(
        handle->second.mount.get(), G_MOUNT_UNMOUNT_NONE, operation, cancellable, State::RemoveRequest::onGioFinished,
        request.release()
    );
    break;
  }
}

void luciole::mergeRemovableMounts(
    std::vector<Drive>& drives, std::span<const MountedFilesystem> mounted,
    std::span<const ConfiguredFilesystem> configured
) {
  for (const auto& entry : mounted) {
    if (!entry.removableFallback) {
      continue;
    }
    const auto root = Location::fromPath(entry.path);
    if (std::ranges::contains(drives, root, &Drive::root)) {
      continue;
    }
    // Some volume monitors expose the block volume without attaching its system-managed mount.
    if (const auto volume = std::ranges::find(drives, "volume:" + entry.source, &Drive::key); volume != drives.end()) {
      if (!volume->root) {
        volume->root = root;
        volume->kind = DriveKind::Removable;
        volume->glyph = "device-usb";
      }
      continue;
    }
    const auto* config = configuredFilesystemFor(entry.path, {}, {}, configured);
    drives.push_back({
        .key = "mount:" + root.uri(),
        .label = config ? config->label : root.displayName().value_or(entry.path),
        .glyph = "device-usb",
        .root = root,
        .usage = std::nullopt,
        .iconName = {},
        .kind = DriveKind::Removable,
    });
  }
}

luciole::DriveKind luciole::classifyDrive(const DriveClassification& input) {
  if (input.volumeClass == "network") {
    return DriveKind::Network;
  }
  if (input.volumeClass == "loop" || input.deviceSource.starts_with("/dev/loop")) {
    return DriveKind::Local;
  }
  if (!input.hasDevice
      && ((!input.uriScheme.empty() && !localNonNativeScheme(input.uriScheme))
          || networkFilesystemType(input.filesystemType))) {
    return DriveKind::Network;
  }
  if (input.removable
      || removableDeviceScheme(input.uriScheme)
      || (!input.hasDevice && removableFilesystemType(input.filesystemType))) {
    return DriveKind::Removable;
  }
  return DriveKind::Local;
}

std::string_view luciole::deviceGlyph(std::string_view iconName) {
  static constexpr std::array<std::pair<std::string_view, std::string_view>, 4> kDevices{{
      {"phone", "device-mobile"},
      {"multimedia-player", "device-speaker"},
      // GVfs AFC reports iPads as computer-apple-ipad.
      {"computer-apple-ipad", "device-ipad"},
      {"camera-photo", "camera"},
  }};
  while (!iconName.empty()) {
    if (const auto* found =
            std::ranges::find(kDevices, iconName, &std::pair<std::string_view, std::string_view>::first);
        found != kDevices.end()) {
      return found->second;
    }
    const auto dash = iconName.rfind('-');
    iconName = dash == std::string_view::npos ? std::string_view{} : iconName.substr(0, dash);
  }
  return {};
}
