#include "thumbnails/file_icon_cache.h"

#include "fs/gio_interop.h"
#include "fs/gio_ptr.h"
#include "imaging/svg_rasterizer.h"
#include "system/icon_resolver.h"

#include <algorithm>
#include <array>
#include <deque>
#include <fcntl.h>
#include <unistd.h>
#include <unordered_map>
#include <utility>

namespace {
  constexpr std::size_t kMaxEntries = 128;
  constexpr std::size_t kPixelBudget = 8U * 1024U * 1024U;

  std::string desktopIcon(const std::string& path) {
    if (path.empty()) {
      return {};
    }
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
      return {};
    }
    std::array<char, 256U * 1024U + 1> bytes{};
    std::size_t count = 0;
    while (count < bytes.size()) {
      const auto read = ::read(fd, bytes.data() + count, bytes.size() - count);
      if (read <= 0) {
        break;
      }
      count += static_cast<std::size_t>(read);
    }
    ::close(fd);
    if (count == bytes.size()) {
      return {};
    }
    const std::unique_ptr<GKeyFile, decltype(&g_key_file_unref)> file(g_key_file_new(), &g_key_file_unref);
    if (!g_key_file_load_from_data(file.get(), bytes.data(), count, G_KEY_FILE_NONE, nullptr)) {
      return {};
    }
    const luciole::GString icon(g_key_file_get_string(file.get(), "Desktop Entry", "Icon", nullptr));
    return icon ? icon.get() : "";
  }

  struct IconColorScheme {
    std::vector<std::string> roots;
    std::string stylesheet;
  };

  bool insideRoot(const std::string& path, const std::vector<std::string>& roots) {
    return std::ranges::any_of(roots, [&path](const std::string& root) {
      return path.size() > root.size() && path.starts_with(root) && path[root.size()] == '/';
    });
  }

  luciole::FileIconImage load(const luciole::FileIconSource& source, int size, const IconColorScheme* scheme) {
    IconResolver resolver(true);
    std::vector<std::string> candidates;
    if (const auto icon = desktopIcon(source.desktopFile); !icon.empty()) {
      candidates.push_back(icon);
    }
    if (!source.filePath.empty()) {
      candidates.push_back(source.filePath);
    }
    candidates.insert(candidates.end(), source.names.begin(), source.names.end());
    for (const auto& candidate : candidates) {
      const auto& path = resolver.resolve(candidate, size);
      if (path.empty()) {
        continue;
      }
      auto image = scheme != nullptr && path.ends_with(".svg") && insideRoot(path, scheme->roots)
          ? luciole::rasterizeSvg(path, size, false, scheme->stylesheet)
          : loadImageFile(path, size);
      if (image) {
        return {
            .pixels = std::make_shared<const LoadedImageFile>(std::move(*image)),
            .path = path,
            .symbolic = path.ends_with("-symbolic.svg") || path.ends_with("-symbolic.png"),
            .ready = true,
            .sourceKey = {},
            .revision = {}
        };
      }
    }
    return {.pixels = {}, .path = {}, .symbolic = false, .ready = true, .sourceKey = {}, .revision = {}};
  }

  std::string keyFor(const luciole::FileIconSource& source, int size) {
    std::string key = std::to_string(size);
    const auto append = [&](const std::string& part) { key += ':' + std::to_string(part.size()) + ':' + part; };
    append(source.filePath);
    append(source.desktopFile);
    for (const auto& name : source.names) {
      append(name);
    }
    return key;
  }
} // namespace

struct luciole::FileIconCache::State : std::enable_shared_from_this<State> {
  struct Item {
    std::shared_ptr<FileIconImage> image;
    std::uint64_t used = 0;
    bool transient = false; // Native artwork and launchers need fresh bytes after their last consumer releases them.
    bool stale = false;
    SharedTextureCache::Lease texture;
  };
  struct Request {
    std::shared_ptr<State> owner;
    FileIconSource source;
    std::shared_ptr<FileIconImage> image;
    int pixels = 0;
    std::uint64_t generation = 0;
    std::shared_ptr<const IconColorScheme> colorScheme;
  };
  std::unordered_map<std::string, Item> cache;
  std::deque<Request> pending;
  std::function<void()> changed;
  std::uint64_t generation = 0;
  std::shared_ptr<const IconColorScheme> colorScheme;
  std::uint64_t clock = 0;
  std::size_t active = 0;
  bool alive = true;
  SharedTextureCache& textures;

  explicit State(SharedTextureCache& textures) : textures(textures) {}

  void trim(bool reserveEntry) {
    std::erase_if(cache, [](const auto& item) {
      return item.second.transient && item.second.image->ready && item.second.image.use_count() == 1;
    });
    std::size_t bytes = 0;
    for (const auto& [_, item] : cache) {
      bytes += item.image->pixels ? item.image->pixels->rgba.size() : 0;
    }
    while (cache.size() + (reserveEntry ? 1 : 0) > kMaxEntries || bytes > kPixelBudget) {
      auto oldest = cache.end();
      for (auto it = cache.begin(); it != cache.end(); ++it) {
        if (it->second.image.use_count() == 1 && (oldest == cache.end() || it->second.used < oldest->second.used)) {
          oldest = it;
        }
      }
      if (oldest == cache.end()) {
        break;
      }
      bytes -= oldest->second.image->pixels ? oldest->second.image->pixels->rgba.size() : 0;
      cache.erase(oldest);
    }
  }

  void pump() {
    while (alive && active < 2 && !pending.empty()) {
      auto* request = new Request(std::move(pending.front()));
      pending.pop_front();
      ++active;
      GioPtr<GTask> task(g_task_new(
          nullptr, nullptr,
          [](GObject*, GAsyncResult* result, gpointer) {
            auto* task = G_TASK(result);
            const auto* request = static_cast<Request*>(g_task_get_task_data(task));
            const auto owner = request->owner;
            const std::unique_ptr<FileIconImage> image(
                static_cast<FileIconImage*>(g_task_propagate_pointer(task, nullptr))
            );
            --owner->active;
            if (owner->alive && owner->generation == request->generation && image) {
              image->sourceKey = "icon:" + keyFor(request->source, request->pixels);
              image->revision = "artwork-v1:" + std::to_string(request->generation);
              *request->image = std::move(*image);
              if (request->image->pixels) {
                // Queue upload in this dispatch cycle, before the next cell layout asks for its lease.
                const auto found = owner->cache.find(keyFor(request->source, request->pixels));
                if (found != owner->cache.end()) {
                  const std::weak_ptr<State> weak = owner;
                  found->second.texture = owner->textures.acquirePrepared(
                      {.source = request->image->sourceKey, .revision = request->image->revision},
                      request->image->pixels, nullptr, [weak] {
                        if (const auto state = weak.lock(); state && state->alive && state->changed) {
                          const auto changed = state->changed;
                          changed();
                        }
                      }
                  );
                }
              }
              owner->trim(false);
              const auto changed = owner->changed;
              if (changed) {
                changed();
              }
            }
            owner->pump();
          },
          nullptr
      ));
      g_task_set_task_data(task.get(), request, [](gpointer data) { delete static_cast<Request*>(data); });
      g_task_run_in_thread(task.get(), [](GTask* task, gpointer, gpointer data, GCancellable*) {
        const auto& request = *static_cast<Request*>(data);
        auto image = std::make_unique<FileIconImage>();
        try {
          *image = load(request.source, request.pixels, request.colorScheme.get());
        } catch (const std::exception&) {
          image->ready = true;
        }
        g_task_return_pointer(task, image.release(), [](gpointer data) { delete static_cast<FileIconImage*>(data); });
      });
    }
  }
};

luciole::FileIconCache::FileIconCache() : m_state(std::make_shared<State>(m_textures)) {}
luciole::FileIconCache::~FileIconCache() {
  m_state->alive = false;
  m_state->changed = {};
  m_state->pending.clear();
}
void luciole::FileIconCache::setChangedCallback(std::function<void()> callback) {
  m_state->changed = std::move(callback);
}
void luciole::FileIconCache::setColorScheme(std::vector<std::string> roots, std::string stylesheet) {
  m_state->colorScheme = roots.empty()
      ? nullptr
      : std::make_shared<const IconColorScheme>(
            IconColorScheme{.roots = std::move(roots), .stylesheet = std::move(stylesheet)}
        );
}
void luciole::FileIconCache::invalidate() {
  ++m_state->generation;
  m_state->pending.clear();
  std::erase_if(m_state->cache, [](const auto& item) { return item.second.transient || !item.second.image->pixels; });
  for (auto& [_, item] : m_state->cache) {
    // Keep actual themed artwork drawable during refresh, without mutating previously returned snapshots.
    item.image = std::make_shared<FileIconImage>(*item.image);
    item.image->ready = false;
    item.stale = true;
  }
}
std::shared_ptr<const luciole::FileIconImage>
luciole::FileIconCache::request(const FileIconSource& source, int pixels) {
  m_state->trim(false);
  pixels = std::clamp(pixels, 1, 512);
  const auto key = keyFor(source, pixels);
  if (const auto found = m_state->cache.find(key); found != m_state->cache.end()) {
    found->second.used = ++m_state->clock;
    if (std::exchange(found->second.stale, false)) {
      m_state->pending.push_back(
          {m_state, source, found->second.image, pixels, m_state->generation, m_state->colorScheme}
      );
      m_state->pump();
    }
    return found->second.image;
  }
  m_state->trim(true);
  auto image = std::make_shared<FileIconImage>();
  const bool transient = !source.filePath.empty()
      || !source.desktopFile.empty()
      || std::ranges::any_of(source.names, [](const auto& name) { return name.starts_with('/'); });
  m_state->cache.emplace(
      key, State::Item{.image = image, .used = ++m_state->clock, .transient = transient, .stale = false, .texture = {}}
  );
  m_state->pending.push_back({m_state, source, image, pixels, m_state->generation, m_state->colorScheme});
  m_state->pump();
  return image;
}

void luciole::FileIconCache::imageChanged() {
  if (m_state->alive && m_state->changed) {
    m_state->changed();
  }
}
