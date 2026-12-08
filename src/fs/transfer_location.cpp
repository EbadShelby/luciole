#include "fs/gio_interop.h"
#include "fs/transfer_types.h"

#include <algorithm>
#include <optional>
#include <string>
#include <string_view>

namespace {
  using Uri = std::unique_ptr<GUri, decltype(&g_uri_unref)>;
  Uri parsed(const luciole::Location& location, GUriFlags flags = G_URI_FLAGS_NONE) {
    return Uri(g_uri_parse(location.uri().c_str(), flags, nullptr), g_uri_unref);
  }
  std::string folded(const char* value) {
    if (!value || !g_utf8_validate(value, -1, nullptr)) {
      return {};
    }
    const luciole::GString text(g_utf8_casefold(value, -1));
    return text.get();
  }
  // The scheme of a URI without credentials, query or fragment, which names a host unless it is file: or admin:.
  std::optional<std::string> plainScheme(const luciole::Location& location) {
    const auto uri = parsed(location, static_cast<GUriFlags>(G_URI_FLAGS_ENCODED | G_URI_FLAGS_HAS_PASSWORD));
    if (!uri || g_uri_get_password(uri.get()) || g_uri_get_query(uri.get()) || g_uri_get_fragment(uri.get())) {
      return std::nullopt;
    }
    std::string scheme(g_uri_get_scheme(uri.get()));
    const char* host = g_uri_get_host(uri.get());
    if (scheme != "file" && scheme != "admin" && (!host || !*host)) {
      return std::nullopt;
    }
    return scheme;
  }
  // AFC port 1 is the media filesystem. Port 3 exposes a virtual list of applications, each
  // with its own Documents directory. Neither a mount root nor an application entry is a file.
  struct AfcPlace {
    std::string host, path;
    int port;
    bool item() const { return path != "/" && (port == 1 || path.find('/', 1) != std::string::npos); }
    bool destination() const { return port == 1 || path != "/"; }
  };
  std::optional<AfcPlace> afcPlace(const luciole::Location& location) {
    if (!location.uri().starts_with("afc:")) {
      return {};
    }
    const auto uri = parsed(location, G_URI_FLAGS_ENCODED);
    if (!uri
        || !g_uri_get_host(uri.get())
        || !*g_uri_get_host(uri.get())
        || g_uri_get_userinfo(uri.get())
        || g_uri_get_query(uri.get())
        || g_uri_get_fragment(uri.get())) {
      return {};
    }
    const int port = g_uri_get_port(uri.get()) < 0 ? 1 : g_uri_get_port(uri.get());
    if (port != 1 && port != 3) {
      return {};
    }
    const luciole::GString decoded(g_uri_unescape_string(g_uri_get_path(uri.get()), "/"));
    if (!decoded || !g_utf8_validate(decoded.get(), -1, nullptr)) {
      return {};
    }
    std::string path(decoded.get());
    if (path.empty()) {
      path = "/";
    }
    // Validate separators before removing the optional trailing slash.
    if (!path.starts_with('/')
        || path.contains("//")
        || path.contains("/./")
        || path.ends_with("/.")
        || path.contains("/../")
        || path.ends_with("/..")) {
      return {};
    }
    if (path.size() > 1 && path.ends_with('/')) {
      path.pop_back();
    }
    return AfcPlace{g_uri_get_host(uri.get()), std::move(path), port};
  }
  bool sameAfcMount(const AfcPlace& a, const AfcPlace& b) {
    return a.port == b.port && g_ascii_strcasecmp(a.host.c_str(), b.host.c_str()) == 0;
  }
  int smbPort(GUri* uri) {
    const auto value = g_uri_get_port(uri);
    return value < 0 ? 445 : value;
  }
  std::optional<std::string> smbPath(const luciole::Location& source, const luciole::Location& target) {
    if (!source.uri().starts_with("smb:") || !target.uri().starts_with("smb:")) {
      return {};
    }
    const auto a = parsed(source), b = parsed(target);
    if (!a
        || !b
        || std::string_view(g_uri_get_scheme(a.get())) != "smb"
        || std::string_view(g_uri_get_scheme(b.get())) != "smb"
        || folded(g_uri_get_host(a.get())) != folded(g_uri_get_host(b.get()))
        || smbPort(a.get()) != smbPort(b.get())) {
      return {};
    }
    return folded(g_uri_get_path(b.get()));
  }
} // namespace

bool luciole::transferLocationSupported(const Location& location) {
  const auto scheme = plainScheme(location);
  if (scheme == "file") {
    return location.isNative() && location.nativePath().has_value();
  }
  if (scheme == "admin") {
    return location.isAdmin();
  }
  if (scheme == "afc") {
    const auto place = afcPlace(location);
    return place && place->item();
  }
  return scheme == "sftp" || scheme == "smb" || scheme == "dav" || scheme == "davs";
}

bool luciole::transferDeviceSource(const Location& location) {
  const auto scheme = plainScheme(location);
  return (scheme == "mtp" || scheme == "gphoto2") && !location.isDeviceRoot();
}

bool luciole::transferDeviceDestination(const Location& location) {
  return plainScheme(location) == "mtp" && !location.isDeviceRoot();
}

bool luciole::transferDestinationSupported(const Location& location) {
  if (const auto place = afcPlace(location)) {
    return place->destination();
  }
  return transferLocationSupported(location) || transferDeviceDestination(location);
}

bool luciole::transferSupported(const Location& source, const Location& destination) {
  if (transferDeviceDestination(destination)) {
    const auto a = parsed(source), b = parsed(destination);
    const bool samePhone = transferDeviceSource(source)
        && a
        && b
        && std::string_view(g_uri_get_scheme(a.get())) == g_uri_get_scheme(b.get())
        && g_strcmp0(g_uri_get_host(a.get()), g_uri_get_host(b.get())) == 0;
    return samePhone || (plainScheme(source) == "file" && transferLocationSupported(source));
  }
  return transferDestinationSupported(destination)
      && (transferLocationSupported(source) || (transferDeviceSource(source) && destination.isNative()));
}

std::optional<std::string> luciole::transferLinkTarget(const Location& source, const Location& destination) {
  if (!transferLocationSupported(source) || !transferLocationSupported(destination)) {
    return {};
  }
  if (source.uri().starts_with("file:") && destination.uri().starts_with("file:")) {
    return source.nativePath();
  }
  const auto a = parsed(source, G_URI_FLAGS_ENCODED), b = parsed(destination, G_URI_FLAGS_ENCODED);
  if (!a
      || !b
      || std::string_view(g_uri_get_scheme(a.get())) != "sftp"
      || std::string_view(g_uri_get_scheme(b.get())) != "sftp"
      || g_ascii_strcasecmp(g_uri_get_host(a.get()), g_uri_get_host(b.get())) != 0
      || g_strcmp0(g_uri_get_userinfo(a.get()), g_uri_get_userinfo(b.get())) != 0
      || (g_uri_get_port(a.get()) < 0 ? 22 : g_uri_get_port(a.get()))
          != (g_uri_get_port(b.get()) < 0 ? 22 : g_uri_get_port(b.get()))) {
    return {};
  }
  // Preserve literal filename bytes rather than URI escapes; unescape rejects embedded NUL.
  const GString path(g_uri_unescape_string(g_uri_get_path(a.get()), nullptr));
  return path && path.get()[0] == '/' ? std::optional<std::string>(path.get()) : std::nullopt;
}

// SMB names are commonly case-insensitive. Conservatively treat case-folded aliases
// as the same operation target even when the GFile URI preserves their spelling.
bool luciole::transferLocationsEqual(const Location& source, const Location& target) {
  if (source == target) {
    return true;
  }
  if (source.isAdmin() || target.isAdmin()) {
    const auto a = source.unprivilegedLocation().value_or(source);
    const auto b = target.unprivilegedLocation().value_or(target);
    return a == b;
  }
  if (const auto a = afcPlace(source)) {
    const auto b = afcPlace(target);
    return b && sameAfcMount(*a, *b) && a->path == b->path;
  }
  const auto path = smbPath(source, target);
  if (!path) {
    return false;
  }
  const auto a = parsed(source);
  return folded(g_uri_get_path(a.get())) == *path;
}
bool luciole::transferLocationInside(const Location& child, const Location& parent) {
  if (child.isAdmin() || parent.isAdmin()) {
    const auto a = child.unprivilegedLocation().value_or(child);
    const auto b = parent.unprivilegedLocation().value_or(parent);
    return a.isInside(b);
  }
  if (const auto a = afcPlace(parent)) {
    const auto b = afcPlace(child);
    return b
        && sameAfcMount(*a, *b)
        && a->path != b->path
        && b->path.starts_with(a->path.ends_with('/') ? a->path : a->path + '/');
  }
  if (child.isInside(parent)) {
    return true;
  }
  const auto path = smbPath(parent, child);
  if (!path) {
    return false;
  }
  const auto a = parsed(parent);
  auto prefix = folded(g_uri_get_path(a.get()));
  if (!prefix.ends_with('/')) {
    prefix += '/';
  }
  return path->starts_with(prefix);
}

bool luciole::transferAffectsLocation(
    const std::vector<TransferResult>& results, const Location& location, bool recursive
) {
  const auto affected = [&](const Location& item) {
    const auto parent = item.parent();
    return transferLocationsEqual(item, location)
        || transferLocationInside(location, item)
        || (parent && transferLocationsEqual(*parent, location))
        || (recursive && transferLocationInside(item, location));
  };
  return std::ranges::any_of(results, [&](const auto& result) {
    // Root locations cover their merge children too. Never scan the potentially
    // 100000 child outcomes separately on the UI thread.
    return affected(result.source) || (result.destination && affected(*result.destination));
  });
}
