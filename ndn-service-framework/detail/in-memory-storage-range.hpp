#ifndef NDNSF_DETAIL_IN_MEMORY_STORAGE_RANGE_HPP
#define NDNSF_DETAIL_IN_MEMORY_STORAGE_RANGE_HPP

#include <ndn-cxx/ims/in-memory-storage.hpp>

#include <algorithm>
#include <map>
#include <memory>
#include <stdexcept>
#include <vector>

namespace ndn_service_framework::detail {

// Prefer the full-name index. std::lower_bound on IMS forward iterators
// walks the cache even when the requested name has never been published.
template<typename Storage>
auto
imsLowerBoundImpl(const Storage& storage, const ndn::Name& name, int)
  -> decltype(storage.lowerBound(name))
{
  return storage.lowerBound(name);
}

// Compatibility with ndn-cxx versions exposing only ordered iterators.
template<typename Storage>
auto
imsLowerBoundImpl(const Storage& storage, const ndn::Name& name, long)
{
  if (storage.size() == 0) {
    return storage.end();
  }
  return std::lower_bound(storage.begin(), storage.end(), name,
    [] (const ndn::Data& data, const ndn::Name& query) {
      return data.getFullName() < query;
    });
}

/** Find the first full name >= name. Keep the cache lock while inspecting the range. */
template<typename Storage>
auto
imsLowerBound(const Storage& storage, const ndn::Name& name)
{
  return imsLowerBoundImpl(storage, name, 0);
}

/** Check for conflicts before restoring any evicted packet.
 *  The caller authorizes the batch and holds the IMS lock.
 */
template<typename Storage, typename Satisfy>
void
restoreWrappedOriginals(Storage& storage,
                        const std::vector<std::shared_ptr<const ndn::Data>>& packets,
                        Satisfy satisfy)
{
  std::map<ndn::Name, const ndn::Data*> originals;
  for (const auto& packet : packets) {
    const auto [it, inserted] = originals.emplace(packet->getName(), packet.get());
    if (!inserted && it->second->wireEncode() != packet->wireEncode())
      throw std::invalid_argument("wrapped key original batch conflict");
  }
  bool missing = false;
  for (const auto& [name, original] : originals) {
    bool resident = false;
    // A matching digest does not exclude a conflicting variant under the same name.
    for (auto it = imsLowerBound(storage, name);
         it != storage.end() && name.isPrefixOf(it->getFullName()); ++it) {
      if (it->getName() != name)
        continue;
      if (it->wireEncode() != original->wireEncode())
        throw std::invalid_argument("immutable wrapped key original conflict");
      resident = true;
    }
    missing |= !resident;
  }
  // An insertion may evict another packet in the batch. Replay in the original
  // order on a partial miss, and skip all inserts only for a fully resident batch.
  for (const auto& item : originals) {
    if (missing)
      storage.insert(*item.second);
    satisfy(*item.second);
  }
}

} // namespace ndn_service_framework::detail

#endif // NDNSF_DETAIL_IN_MEMORY_STORAGE_RANGE_HPP
