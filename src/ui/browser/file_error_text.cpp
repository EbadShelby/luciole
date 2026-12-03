#include "ui/browser/file_error_text.h"

#include "i18n/i18n.h"

std::string luciole::fileErrorText(const FileError& error) {
  if (!error.message.empty()) {
    return error.message;
  }
  using Kind = FileErrorKind;
  switch (error.kind) {
  case Kind::Missing:
    return i18n::tr("errors.file.not-found");
  case Kind::Denied:
    return i18n::tr("errors.file.permission-denied");
  case Kind::NotDirectory:
    return i18n::tr("errors.file.not-folder");
  case Kind::IsDirectory:
    return i18n::tr("errors.file.is-folder");
  case Kind::Exists:
    return i18n::tr("errors.file.exists");
  case Kind::NotEmpty:
    return i18n::tr("errors.file.not-empty");
  case Kind::NameTooLong:
    return i18n::tr("errors.file.name-too-long");
  case Kind::NoSpace:
    return i18n::tr("errors.file.no-space");
  case Kind::ReadOnly:
    return i18n::tr("errors.file.read-only");
  case Kind::InvalidArgument:
    return i18n::tr("errors.file.invalid-request");
  case Kind::WouldRecurse:
    return i18n::tr("errors.file.into-itself");
  case Kind::WouldMerge:
    return i18n::tr("errors.file.would-merge");
  case Kind::NotMounted:
    return i18n::tr("errors.file.not-mounted");
  case Kind::Unavailable:
    return i18n::tr("errors.file.location-unavailable");
  case Kind::Unsupported:
    return i18n::tr("errors.file.not-supported");
  case Kind::Changed:
    return i18n::tr("errors.file.source-changed");
  case Kind::Cancelled:
    return i18n::tr("common.cancelled-message");
  case Kind::Other:
    break;
  }
  return i18n::tr("errors.file.failed");
}

std::string luciole::fileErrorText(const std::optional<FileError>& error) {
  return error ? fileErrorText(*error) : std::string{};
}

std::string luciole::nameErrorText(const FileError& error, std::string_view missing) {
  using Kind = FileErrorKind;
  switch (error.kind) {
  case Kind::Exists:
  case Kind::NotEmpty:
    return i18n::tr("errors.file.exists");
  case Kind::NameTooLong:
    return i18n::tr("errors.file.path-too-long");
  case Kind::Denied:
    return i18n::tr("errors.file.permission-denied");
  case Kind::Missing:
    return missing.empty() ? i18n::tr("errors.file.parent-not-found") : std::string(missing);
  default:
    return fileErrorText(error);
  }
}
