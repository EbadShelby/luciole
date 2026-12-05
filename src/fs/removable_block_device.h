#pragma once

#include <filesystem>
#include <sys/types.h>

namespace luciole {
  // Worker-only. Follow partitions and mapped devices to their physical transport in sysfs.
  bool removableBlockDevice(const std::filesystem::path& sysfsDevice);
  bool removableBlockDevice(dev_t device);
} // namespace luciole
