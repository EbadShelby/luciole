#include "fs/removable_block_device.h"

#include <format>
#include <fstream>
#include <set>
#include <sys/sysmacros.h>

namespace fs = std::filesystem;

namespace {
  std::string attribute(const fs::path& path) {
    std::ifstream file(path);
    std::string value;
    file >> value;
    return value;
  }

  std::string subsystem(const fs::path& device) {
    std::error_code error;
    auto target = fs::read_symlink(device / "subsystem", error);
    if (error) {
      return {};
    }
    if (!target.has_filename()) {
      target = target.parent_path();
    }
    return target.filename().native();
  }

  bool usbRootHub(const fs::path& device) {
    const auto devnum = attribute(device / "devnum");
    return devnum == "1" || (devnum.empty() && device.filename().native().starts_with("usb"));
  }

  bool removableBlock(const fs::path& link, std::set<fs::path>& visited) {
    std::error_code error;
    auto device = fs::canonical(link, error);
    if (error || !visited.insert(device).second) {
      return false;
    }
    if (fs::exists(device / "partition", error)) {
      device = device.parent_path();
      if (!visited.insert(device).second) {
        return false;
      }
    }
    for (const auto& slave : fs::directory_iterator(device / "slaves", error)) {
      if (removableBlock(slave.path(), visited)) {
        return true;
      }
    }
    for (auto parent = device; parent != parent.root_path() && parent.filename() != "devices";
         parent = parent.parent_path()) {
      const auto removable = attribute(parent / "removable");
      const auto cardType = attribute(parent / "type");
      if (removable == "1"
          || removable == "removable"
          || cardType == "SD"
          || cardType == "SDcombo") { // check-i18n:ignore-line
        return true;
      }
      // USB storage with RMB=0 on ports lacking ACPI metadata reports "unknown"; root hubs also do, so exclude them.
      if (removable == "unknown" && subsystem(parent) == "usb" && !usbRootHub(parent)) {
        return true;
      }
    }
    return false;
  }
} // namespace

bool luciole::removableBlockDevice(const fs::path& sysfsDevice) {
  std::set<fs::path> visited;
  return !sysfsDevice.empty() && removableBlock(sysfsDevice, visited);
}

bool luciole::removableBlockDevice(dev_t device) {
  return major(device) != 0
      && removableBlockDevice(
             std::format("/sys/dev/block/{}:{}", major(device), minor(device))
      ); // check-i18n:ignore-line
}
