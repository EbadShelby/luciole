#include "ui/dialogs/mount_dialog.h"

#include "i18n/i18n.h"
#include "ui/builders.h"
#include "ui/controls/input.h"
#include "ui/controls/scroll_view.h"
#include "ui/dialogs/dialog_chrome.h"

MountDialog::MountDialog(
    const luciole::MountPrompt& prompt, std::function<bool(luciole::MountCredentials)> submit,
    const std::function<void(std::size_t)>& choose, std::function<void()> cancel
)
    : m_submit(std::move(submit)) {
  setDirection(FlexDirection::Vertical);
  setAlign(FlexAlign::Stretch);
  luciole::applyDialogStyle(*this);
  const bool device = prompt.purpose == luciole::MountPurpose::Device;
  const auto title = device
      ? (prompt.password ? i18n::tr("mounts.dialog.unlock-title") : i18n::tr("mounts.dialog.drive-confirm-title"))
      : (prompt.password ? i18n::tr("mounts.dialog.server-title") : i18n::tr("mounts.dialog.server-confirm-title"));
  addChild(luciole::dialogHeader(title, device ? "database" : "network", cancel));
  auto scroll = ui::scrollView({.viewportPaddingH = 0.0F, .viewportPaddingV = 0.0F, .flexGrow = 1.0F});
  scroll->content()->setDirection(FlexDirection::Vertical);
  scroll->content()->setAlign(FlexAlign::Stretch);
  scroll->content()->setGap(Style::spaceSm);
  auto& body = *scroll->content();
  body.addChild(ui::label({.text = prompt.message, .maxLines = 4, .configure = [](Label& label) {
                             label.setUseMarkup(false);
                           }}));
  const auto field = [&](const std::string& label, Input** out, const std::string& value, bool password) {
    body.addChild(
        ui::label(
            {.text = label, .fontSize = Style::fontSizeCaption, .color = colorSpecFromRole(ColorRole::OnSurfaceVariant)}
        )
    );
    body.addChild(
        ui::input({.out = out, .value = value, .passwordMode = password, .onSubmit = [this](const std::string&) {
                     this->submit(false);
                   }})
    );
  };
  if (prompt.password) {
    if (prompt.flags & G_ASK_PASSWORD_NEED_USERNAME) {
      field(i18n::tr("mounts.field.username"), &m_user, prompt.user, false);
    }
    if (prompt.flags & G_ASK_PASSWORD_NEED_DOMAIN) {
      field(i18n::tr("mounts.field.domain"), &m_domain, prompt.domain, false);
    }
    if (prompt.flags & G_ASK_PASSWORD_NEED_PASSWORD) {
      field(i18n::tr("mounts.field.password"), &m_password, {}, true);
    }
  } else {
    for (std::size_t i = 0; i < prompt.choices.size(); ++i) {
      body.addChild(ui::button({.text = prompt.choices[i], .variant = ButtonVariant::Ghost, .onClick = [choose, i] {
                                  choose(i);
                                }}));
    }
  }
  addChild(std::move(scroll));
  addChild(ui::label({.out = &m_error, .color = colorSpecFromRole(ColorRole::Error), .maxLines = 2}));
  auto footer = ui::row({.align = FlexAlign::Center, .justify = FlexJustify::End, .gap = Style::spaceSm});
  footer->addChild(
      ui::button({.text = i18n::tr("common.cancel"), .variant = ButtonVariant::Default, .onClick = std::move(cancel)})
  );
  if (prompt.password) {
    if (prompt.flags & G_ASK_PASSWORD_ANONYMOUS_SUPPORTED) {
      footer->addChild(
          ui::button({.text = i18n::tr("mounts.field.guest"), .variant = ButtonVariant::Default, .onClick = [this] {
                        this->submit(true);
                      }})
      );
    }
    footer->addChild(
        ui::button(
            {.text = device ? i18n::tr("mounts.dialog.unlock") : i18n::tr("mounts.dialog.connect"),
             .variant = ButtonVariant::Primary,
             .onClick = [this] { this->submit(false); }}
        )
    );
  }
  addChild(std::move(footer));
}
void MountDialog::submit(bool guest) {
  if (!guest && m_user && m_user->value().empty()) {
    m_error->setText(i18n::tr("mounts.field.username-required"));
    markLayoutDirty();
    return;
  }
  luciole::MountCredentials credentials{
      m_user ? m_user->value() : "", m_domain ? m_domain->value() : "", m_password ? m_password->value() : "", guest
  };
  if (!m_submit(std::move(credentials))) {
    m_error->setText(i18n::tr("mounts.dialog.request-expired"));
    markLayoutDirty();
  }
}
InputArea* MountDialog::focusArea() const {
  const auto* field = m_user && m_user->value().empty() ? m_user : m_password ? m_password : m_user;
  return field ? field->inputArea() : nullptr;
}
