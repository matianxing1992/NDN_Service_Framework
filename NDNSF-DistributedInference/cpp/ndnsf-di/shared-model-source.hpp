#ifndef NDNSF_DI_SHARED_MODEL_SOURCE_HPP
#define NDNSF_DI_SHARED_MODEL_SOURCE_HPP

#include "model-object-keys.hpp"
#include "NativeProviderResidencyV4.hpp"

#include <functional>
#include <mutex>

namespace ndnsf::di {

/** One local experiment Provider's view of immutable encrypted model objects.
 * Only the separate preparation run may populate the source. Every measured
 * run starts with its own inventory and fresh writable assembly directory.
 */
class NativeSharedModelSource
{
public:
  explicit NativeSharedModelSource(const NativeJson& config);

  void
  apply(NativeProviderResidencySnapshotV4& snapshot) const;

  /** Fetch missing objects under the current authority. A failure leaves the
   * lease without a local reader and does not change the offer inventory.
   */
  std::uint64_t
  acquire(NativeStoredModelObjectKeyLease& lease, const NativeJson& candidate,
          const std::function<std::vector<std::uint8_t>(const ndn::Name&)>& fetch,
          const std::function<bool()>& active,
          const std::function<void(const ndn::Name&)>& verified = {});

  /** Commit only an admitted local completion. Retain no keys after lease retirement. */
  void
  complete(const std::set<std::string>& admittedNames);

private:
  struct Object
  {
    std::string digest;
    std::uint64_t bytes;
  };

  std::string m_root;
  bool m_prepare = false;
  std::string m_publication;
  std::map<std::string, Object> m_objects;
  std::map<std::string, std::set<std::string>> m_roles;
  mutable std::mutex m_mutex;
  std::set<std::string> m_visible;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_SHARED_MODEL_SOURCE_HPP
