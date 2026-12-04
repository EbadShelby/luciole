#pragma once

#include "fs/directory_session.h"
#include "model/directory_options.h"
#include "model/metadata_role.h"

#include <span>
#include <utility>

namespace luciole {
  struct SelectionFact {
    std::string label, value;
    MetadataRole role = MetadataRole::Other;
  };
  using SelectionFacts = std::vector<SelectionFact>;
  // Reads selected entries only, with one worker and one replaceable latest request.
  // Large selections explicitly report the 4096-item inspection limit. No folder traversal.
  class SelectionDetailsService {
  public:
    SelectionDetailsService();
    ~SelectionDetailsService();
    SelectionDetailsService(const SelectionDetailsService&) = delete;
    SelectionDetailsService& operator=(const SelectionDetailsService&) = delete;
    void show(std::span<const DirectoryEntry> entries, TimeFormat timeFormat = TimeFormat::Hour24);
    void clear();
    void setChangedCallback(std::function<void()> changed);
    const SelectionFacts& fields() const;
    bool busy() const;

  private:
    struct State;
    std::shared_ptr<State> m_state;
  };
} // namespace luciole
