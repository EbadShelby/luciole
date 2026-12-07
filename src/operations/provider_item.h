#pragma once

#include "fs/cancel_token.h"
#include "fs/gio_interop.h"
#include "fs/location.h"

#include <functional>

namespace luciole {
  struct DirectoryEntry;
  // Worker-only revision checks for provider operations. These are ordinary provider revalidation,
  // not descriptor-relative protection against hostile concurrent path changes.
  class ProviderItem {
  public:
    // MTP and administrator objects require identity; other providers may only supply revision facts.
    // Containing directories can lack item IDs, including protected device storage roots.
    enum class Proof { Identity, Revision, ContainingDirectory };
    ProviderItem(Location location, const CancelToken& token, bool follow = false, Proof proof = Proof::Identity);
    ProviderItem(const ProviderItem& other);
    ProviderItem(ProviderItem&&) noexcept = default;
    ProviderItem& operator=(ProviderItem&&) noexcept = default;
    const Location& location() const { return m_location; }
    std::optional<FileIdentity> identity() const;
    Proof proof() const { return m_proof; }
    std::string filesystem() const;
    // Bind worker-captured facts to the selected listing, not a newly substituted object.
    void requireSelection(const DirectoryEntry& entry) const;
    bool directory() const;
    void requireCurrent(const CancelToken& token, bool content = true, bool deleting = false) const;

  private:
    Location m_location;
    GioPtr<GFileInfo> m_info;
    bool m_follow;
    Proof m_proof;
  };

  // No overwrite. File data stays private until write and close have succeeded.
  Location createProviderItem(
      const ProviderItem& parent, const std::string& name, bool folder, const CancelToken& token,
      const std::function<void(GOutputStream*)>& write
  );
  Location renameProviderItem(const ProviderItem& source, const std::string& name, const CancelToken& token);
  // Captures and revalidates a non-following tree before deletion. Cancellation leaves completed effects intact.
  // Direct providers pass the captured containing directory. Their folder deletion may be recursive on
  // the server, so additionally verify exact children before mutation and emptiness before removing folders.
  void deleteProviderTree(
      const ProviderItem& root, const CancelToken& token, bool& changed, const ProviderItem* parent = nullptr
  );
} // namespace luciole
