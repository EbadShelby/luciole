#include "ui/browser/file_tooltip.h"

#include "browser/time_format.h"
#include "fs/file_query.h"
#include "i18n/i18n.h"

#include <utility>

bool luciole::sameTooltipFile(const FileTooltipTarget& a, const FileTooltipTarget& b) {
  return a.context == b.context
      && a.entry.id == b.entry.id
      && a.entry.location() == b.entry.location()
      && a.entry.identity() == b.entry.identity()
      && a.timeFormat == b.timeFormat;
}

struct luciole::FileTooltipData::State {
  std::function<void()> changed;
  std::optional<FileTooltipTarget> target;
  FileDetails details;
  CancelToken token;
  std::uint64_t serial = 0;
  bool pending = false;
  std::string error;
};

luciole::FileTooltipData::FileTooltipData(std::function<void()> changed) : m_state(std::make_shared<State>()) {
  m_state->changed = std::move(changed);
}
luciole::FileTooltipData::~FileTooltipData() { clear(); }

void luciole::FileTooltipData::clear() {
  m_state->token.cancel();
  ++m_state->serial;
  m_state->target.reset();
  m_state->pending = false;
}

void luciole::FileTooltipData::show(const FileTooltipTarget& target) {
  if (m_state->target && sameTooltipFile(*m_state->target, target)) {
    return;
  }
  clear();
  m_state->target = target;
  m_state->error.clear();
  m_state->details = {
      .type = target.entry.type,
      .displayName = target.entry.displayName(),
      .typeDescription = target.typeLabel,
      .size = target.entry.size,
      .modifiedSeconds = target.entry.modifiedSeconds,
      .identity = target.entry.identity(),
      .linkTarget = std::nullopt,
  };
  refresh();
}

void luciole::FileTooltipData::refresh() {
  auto& state = *m_state;
  if (!state.target || state.pending) {
    return;
  }
  state.pending = true;
  state.token = CancelToken{};
  const auto serial = state.serial;
  queryFileDetails(state.target->entry.location(), state.token, [weak = std::weak_ptr(m_state), serial](auto reply) {
    const auto state = weak.lock();
    if (!state || !state->target || state->serial != serial) {
      return;
    }
    state->pending = false;
    const auto identity = state->target->entry.identity();
    if (!reply || (identity && reply->identity != identity)) {
      state->details = {};
      state->error =
          reply ? i18n::tr("preview.tooltip.source-changed") : i18n::tr("preview.tooltip.metadata-unavailable");
    } else {
      state->details = std::move(*reply);
      state->error.clear();
    }
    state->changed();
  });
}

std::vector<TooltipRow> luciole::FileTooltipData::rows() const {
  const auto& state = *m_state;
  if (!state.target) {
    return {};
  }
  std::vector<TooltipRow> rows{
      {i18n::tr("common.name"), state.details.displayName.value_or(state.target->entry.displayName())}
  };
  if (!state.error.empty()) {
    rows.push_back({i18n::tr("preview.tooltip.status"), state.error});
    return rows;
  }
  rows.push_back({i18n::tr("common.type"), state.details.typeDescription.value_or(i18n::tr("common.unknown"))});
  if (state.details.type != FileType::Directory) {
    rows.push_back(
        {i18n::tr("common.size"),
         state.details.size ? i18n::trp("preview.tooltip.bytes", static_cast<long>(*state.details.size))
                            : i18n::tr("common.unknown")}
    );
  }
  rows.push_back(
      {i18n::tr("common.modified"), formatExactTimestamp(state.details.modifiedSeconds, state.target->timeFormat, true)}
  );
  if (state.details.linkTarget) {
    rows.push_back({i18n::tr("preview.tooltip.target"), *state.details.linkTarget, TextEllipsize::Middle});
  }
  return rows;
}
