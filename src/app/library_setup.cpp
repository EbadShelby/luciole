#include "app/library_setup.h"

#include "config/keybinds.h"
#include "core/application_identity.h"
#include "core/ui_strings.h"
#include "i18n/i18n.h"
#include "imaging/pixbuf_image_decoder.h"
#include "ui/palette_file.h"
#include "ui/style.h"

#include <string_view>
namespace luciole {
  void initializeLibrary() {
    // lib finds assets via LUCIOLE_APP_ASSETS_DIR, then beside the binary (build tree), then the install prefix.
    setApplicationIdentity({.name = "luciole", .envPrefix = "LUCIOLE"});
    i18n::Service::instance().init();
    Style::setRtl(i18n::Service::instance().rtl());
    setUiStrings({
        .keyName = [](std::string_view name) { return keybindKeyNameLabel(name); },
        .selectPlaceholder = [] { return i18n::tr("app.setup.select-placeholder"); },
    });
    installPixbufImageDecoder();
    // PaletteWatcher applies colors.toml once the main loop owner exists.
    setPalette(defaultPalette(ColorScheme::Dark));
  }
} // namespace luciole
