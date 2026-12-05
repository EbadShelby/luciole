#pragma once

#include "fs/file_error.h"
#include "fs/location.h"

#include <cstdint>
#include <expected>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace luciole {
  class LocationMount;
  struct MountedFilesystem;
  struct ConfiguredFilesystem;
  struct DriveUsage {
    std::uint64_t used = 0;
    std::uint64_t size = 0;
    bool operator==(const DriveUsage&) const = default;
  };

  // How a mounted drive is removed, chosen as GNOME Files does: power off a hot-plugged drive that supports it,
  // else eject removable media, else unmount.
  enum class DriveRemoval : std::uint8_t { None, Unmount, Eject, PowerOff };

  // A process GIO reports as keeping a drive busy.
  struct DriveBlocker {
    int pid = 0;
    std::string name;
  };

  struct DriveRemoveResult {
    // Empty on success or cancellation.
    std::string error;
    // Set when open files kept the drive busy; nothing was unmounted then.
    bool busy = false;
    // Set when the user cancelled or dismissed an authentication prompt.
    bool cancelled = false;
    std::vector<DriveBlocker> blockers;
  };

  // Sidebar grouping for a volume or mount.
  enum class DriveKind : std::uint8_t { Local, Removable, Network };

  // A sidebar entry for the root filesystem, a GIO volume or mount, or a mount from the system snapshot.
  struct Drive {
    // Stable while the device stays attached; identifies the drive across change notifications.
    std::string key;
    std::string label;
    std::string glyph;
    // Set while mounted.
    std::optional<Location> root;
    // Set while mounted and GIO allows removing the drive.
    DriveRemoval removal = DriveRemoval::None;
    // Filesystem usage of the mounted root; null until queried, when unmounted, or when the size is unknown.
    std::optional<DriveUsage> usage;
    // A system-owned automount can be opened while its filesystem is idle. This is not a mounted root.
    std::optional<Location> activation = std::nullopt;
    // The GIO icon name, without "-symbolic", when it names no standard device kind. A udev rule can set it
    // through ID_MEDIA_PLAYER_ICON_NAME; the UI shows the glyph of that name, if any, in place of `glyph`.
    std::string iconName;
    DriveKind kind = DriveKind::Local;
    bool operator==(const Drive&) const = default;
  };

  struct DriveClassification {
    std::string_view volumeClass;
    std::string_view uriScheme;
    std::string_view filesystemType;
    std::string_view deviceSource;
    bool hasDevice = false;
    bool removable = false;
  };

  // Classifies a volume or mount into Drives, Removable, or Remote.
  DriveKind classifyDrive(const DriveClassification& input);

  // Fill in mounted external filesystems the desktop volume monitor did not report.
  void mergeRemovableMounts(
      std::vector<Drive>& drives, std::span<const MountedFilesystem> mounted,
      std::span<const ConfiguredFilesystem> configured
  );

  // The glyph for a freedesktop device icon name such as "phone" or "camera-photo", tried with trailing
  // "-part"s removed so "phone-samsung-galaxy-s" maps as "phone". Empty for any other name.
  std::string_view deviceGlyph(std::string_view iconName);

  // Main-context view of GIO's volume monitor. Callbacks run on the main context and must not throw.
  class DriveMonitor {
  public:
    DriveMonitor();
    ~DriveMonitor();
    DriveMonitor(const DriveMonitor&) = delete;
    DriveMonitor& operator=(const DriveMonitor&) = delete;

    // Starts GIO's volume monitor; drives() holds only the root filesystem before. Blocks while GIO starts its
    // monitor services, so the application calls it after its first frame. Idempotent.
    void start();

    // Local drives, removable devices, then network shares; "/" stays first and surviving entries keep their order.
    const std::vector<Drive>& drives() const;
    const Drive* find(const std::string& key) const;
    void setChangedCallback(std::function<void()> callback);
    // Re-queries usage of every mounted drive asynchronously; a drive with a query in flight is skipped.
    void refreshUsage();
    // Runs on the main context when a drive's usage changes. Must not throw.
    void setUsageChangedCallback(std::function<void()> callback);
    // Mounts the drive if needed; done receives the root, or an error message.
    void
    mount(const std::string& key, LocationMount& request, std::function<void(std::expected<Location, FileError>)> done);
    // Removes the drive as its `removal` says, without forcing: when files on it are open, nothing is unmounted
    // and the result lists the processes GIO found. When an unprivileged local unmount requires elevated
    // permissions, falls back to UDisks2 or pkexec so Polkit can prompt for authentication.
    void remove(const std::string& key, std::function<void(DriveRemoveResult)> done);

  private:
    struct State;
    std::shared_ptr<State> m_state;
  };
} // namespace luciole
