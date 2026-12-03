#include "ui/dialogs/archive_dialog.h"

#include "i18n/i18n.h"
#include "ui/builders.h"
#include "ui/controls/input.h"
#include "ui/controls/label.h"
#include "ui/controls/scroll_view.h"
#include "ui/controls/segmented.h"
#include "ui/dialogs/dialog_chrome.h"

#include <utility>

ArchiveDialog::ArchiveDialog(
    bool compress, std::string name, std::string destination,
    std::function<std::string(
        const std::string&, const std::string&, luciole::ArchiveFormat, luciole::ArchiveCompressionLevel,
        const std::string&
    )>
        submit,
    std::function<void()> cancel, std::size_t archiveCount
)
    : m_submit(std::move(submit)) {
  setDirection(FlexDirection::Vertical);
  setAlign(FlexAlign::Stretch);
  luciole::applyDialogStyle(*this);
  const bool batch = !compress && archiveCount > 1;
  addChild(
      luciole::dialogHeader(
          compress    ? i18n::tr("archive.dialog.compress-confirm")
              : batch ? i18n::tr("archive.dialog.extract-many-title")
                      : i18n::tr("archive.dialog.extract-title"),
          compress ? "file-zip" : "archive", cancel
      )
  );
  auto scroll =
      ui::scrollView({.out = &m_scroll, .viewportPaddingH = 0.0F, .viewportPaddingV = 0.0F, .flexGrow = 1.0F});
  scroll->content()->setDirection(FlexDirection::Vertical);
  scroll->content()->setAlign(FlexAlign::Stretch);
  auto body = ui::column({.align = FlexAlign::Stretch, .gap = Style::spaceSm});
  if (compress) {
    body->addChild(ui::label({.text = i18n::tr("archive.dialog.name-label")}));
    body->addChild(ui::input({.out = &m_name, .value = std::move(name), .onSubmit = [this](const std::string&) {
                                this->submit();
                              }}));
    std::vector<ui::SegmentedOption> options;
    for (const auto& format : luciole::archiveFormats()) {
      options.push_back({.label = std::string(format.label), .glyph = {}, .tooltip = std::string(format.suffix)});
    }
    body->addChild(
        ui::segmented(
            {.options = std::move(options),
             .compact = true,
             .equalSegmentWidths = true,
             .onChange = [this](std::size_t index) {
               const auto formats = luciole::archiveFormats();
               std::string value = m_name->value();
               const auto old = formats[m_format].suffix;
               if (value.ends_with(old)) {
                 value.resize(value.size() - old.size());
               }
               m_format = index;
               value += formats[index].suffix;
               m_name->setValue(value);
               showCompression(luciole::archiveCompressionLevelAvailable(formats[index].format));
               if (m_passwordSection) {
                 m_password->setValue("");
                 m_confirmation->setValue("");
                 showPassword(formats[index].format == luciole::ArchiveFormat::Zip);
               }
             }}
        )
    );
    auto compressionSection =
        ui::column({.out = &m_compressionSection, .align = FlexAlign::Stretch, .gap = Style::spaceSm});
    compressionSection->addChild(ui::label({.text = i18n::tr("archive.compression.label")}));
    std::vector<ui::SegmentedOption> levelOptions{
        {.label = i18n::tr("archive.compression.fast"), .glyph = {}, .tooltip = {}},
        {.label = i18n::tr("archive.compression.balanced"), .glyph = {}, .tooltip = {}},
        {.label = i18n::tr("archive.compression.maximum"), .glyph = {}, .tooltip = {}}
    };
    compressionSection->addChild(
        ui::segmented(
            {.options = std::move(levelOptions),
             .selectedIndex = static_cast<std::size_t>(luciole::ArchiveCompressionLevel::Balanced),
             .compact = true,
             .equalSegmentWidths = true,
             .onChange = [this](std::size_t index) { m_level = static_cast<luciole::ArchiveCompressionLevel>(index); }}
        )
    );
    body->addChild(std::move(compressionSection));
    const auto formats = luciole::archiveFormats();
    showCompression(m_format < formats.size() && luciole::archiveCompressionLevelAvailable(formats[m_format].format));
  }
  body->addChild(
      ui::label(
          {.text = compress || batch ? i18n::tr("archive.dialog.destination-label")
                                     : i18n::tr("archive.dialog.output-folder-label")}
      )
  );
  body->addChild(
      ui::input({.out = &m_destination, .value = std::move(destination), .onSubmit = [this](const std::string&) {
                   this->submit();
                 }})
  );
  if (!compress) {
    body->addChild(
        ui::label(
            {.text = batch ? i18n::tr("archive.dialog.extract-many-hint", "count", archiveCount)
                           : i18n::tr("archive.dialog.extract-hint"),
             .fontSize = Style::fontSizeCaption,
             .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
             .maxLines = 2}
        )
    );
  }
  if (compress && luciole::archiveEncryptionAvailable()) {
    auto section = ui::column({.out = &m_passwordSection, .align = FlexAlign::Stretch, .gap = Style::spaceSm});
    section->addChild(ui::label({.text = i18n::tr("archive.password.optional-label")}));
    section->addChild(ui::input({.out = &m_password, .passwordMode = true, .onSubmit = [this](const std::string&) {
                                   this->submit();
                                 }}));
    section->addChild(ui::label({.text = i18n::tr("archive.password.confirm-label")}));
    section->addChild(ui::input({.out = &m_confirmation, .passwordMode = true, .onSubmit = [this](const std::string&) {
                                   this->submit();
                                 }}));
    section->addChild(
        ui::label(
            {.text = i18n::tr("archive.password.encryption-hint"),
             .fontSize = Style::fontSizeCaption,
             .color = colorSpecFromRole(ColorRole::OnSurfaceVariant),
             .maxLines = 2}
        )
    );
    body->addChild(std::move(section));
    const auto formats = luciole::archiveFormats();
    showPassword(m_format < formats.size() && formats[m_format].format == luciole::ArchiveFormat::Zip);
  }
  scroll->content()->addChild(std::move(body));
  addChild(std::move(scroll));
  addChild(ui::label({.out = &m_error, .color = colorSpecFromRole(ColorRole::Error), .height = 40.0F, .maxLines = 2}));
  addChild(
      ui::row(
          {.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = Style::spaceSm},
          ui::button(
              {.text = i18n::tr("common.cancel"), .variant = ButtonVariant::Default, .onClick = std::move(cancel)}
          ),
          ui::button(
              {.text =
                   compress ? i18n::tr("archive.dialog.compress-confirm") : i18n::tr("archive.dialog.extract-confirm"),
               .variant = ButtonVariant::Primary,
               .onClick = [this] { this->submit(); }}
          )
      )
  );
}
void ArchiveDialog::submit() {
  if (m_passwordSection && m_passwordSection->visible()) {
    const auto& password = m_password->value();
    if (const auto problem = luciole::archivePasswordProblem(password)) {
      m_error->setText(*problem);
      return;
    }
    if (password != m_confirmation->value()) {
      m_error->setText(i18n::tr("archive.password.mismatch"));
      return;
    }
  }
  const auto error = m_submit(
      m_name ? m_name->value() : "", m_destination->value(),
      luciole::archiveFormats().empty() ? luciole::ArchiveFormat::Zip : luciole::archiveFormats()[m_format].format,
      m_level, m_passwordSection && m_passwordSection->visible() ? m_password->value() : ""
  );
  m_error->setText(error);
  if (error.empty() && m_passwordSection) {
    m_password->setValue("");
    m_confirmation->setValue("");
  }
  markLayoutDirty();
}
void ArchiveDialog::showPassword(bool visible) {
  m_passwordSection->setVisible(visible);
  m_passwordSection->setParticipatesInLayout(visible);
  markLayoutDirty();
}
void ArchiveDialog::showCompression(bool visible) {
  if (m_compressionSection) {
    m_compressionSection->setVisible(visible);
    m_compressionSection->setParticipatesInLayout(visible);
    markLayoutDirty();
  }
}
InputArea* ArchiveDialog::focusArea() const { return (m_name ? m_name : m_destination)->inputArea(); }
void ArchiveDialog::reveal(const Node* node) { m_scroll->requestScrollIntoView(node); }

ArchivePasswordDialog::ArchivePasswordDialog(
    std::string name, bool retry, std::function<bool(std::string)> submit, std::function<void()> cancel,
    luciole::ArchiveFormat format
)
    : m_submit(std::move(submit)), m_format(format) {
  setDirection(FlexDirection::Vertical);
  setAlign(FlexAlign::Stretch);
  luciole::applyDialogStyle(*this);
  addChild(luciole::dialogHeader(i18n::tr("archive.password.title"), "lock", cancel));
  addChild(ui::label({.text = std::move(name), .maxLines = 2, .configure = [](Label& label) {
                        label.setUseMarkup(false);
                      }}));
  addChild(
      ui::label(
          {.text = retry ? (format == luciole::ArchiveFormat::SevenZip ? i18n::tr("archive.password.unlock-failed")
                                                                       : i18n::tr("archive.password.wrong"))
                         : i18n::tr("archive.password.prompt"),
           .fontSize = Style::fontSizeCaption,
           .color = colorSpecFromRole(retry ? ColorRole::Error : ColorRole::OnSurfaceVariant),
           .maxLines = 2}
      )
  );
  addChild(ui::input({.out = &m_password, .passwordMode = true, .onSubmit = [this](const std::string&) {
                        this->submit();
                      }}));
  addChild(ui::label({.out = &m_error, .color = colorSpecFromRole(ColorRole::Error), .maxLines = 2}));
  addChild(
      ui::row(
          {.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = Style::spaceSm},
          ui::button(
              {.text = i18n::tr("common.cancel"), .variant = ButtonVariant::Default, .onClick = std::move(cancel)}
          ),
          ui::button(
              {.text = i18n::tr("archive.password.unlock"), .variant = ButtonVariant::Primary, .onClick = [this] {
                 this->submit();
               }}
          )
      )
  );
}
void ArchivePasswordDialog::submit() {
  const auto& password = m_password->value();
  if (password.empty()) {
    m_error->setText(i18n::tr("archive.password.missing"));
  } else if (const auto problem = luciole::archivePasswordProblem(password, m_format)) {
    m_error->setText(*problem);
  } else if (m_submit(password)) {
    m_password->setValue("");
  } else {
    m_error->setText(i18n::tr("archive.password.request-expired"));
  }
  markLayoutDirty();
}
InputArea* ArchivePasswordDialog::focusArea() const { return m_password->inputArea(); }
