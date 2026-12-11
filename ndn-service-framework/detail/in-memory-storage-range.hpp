#ifndef NDNSF_DETAIL_IN_MEMORY_STORAGE_RANGE_HPP
#define NDNSF_DETAIL_IN_MEMORY_STORAGE_RANGE_HPP

#include <ndn-cxx/ims/in-memory-storage.hpp>

#include <algorithm>

namespace ndn_service_framework::detail {

template<typename Storage>
auto
imsLowerBound(const Storage& storage, const ndn::Name& name, int)
  -> decltype(storage.lowerBound(name))
{
  return storage.lowerBound(name);
}

inline ndn::InMemoryStorage::const_iterator
imsLowerBound(const ndn::InMemoryStorage& storage, const ndn::Name& name, long)
{
  if (storage.size() == 0) {
    return storage.end();
  }
  return std::lower_bound(storage.begin(), storage.end(), name,
    [] (const ndn::Data& data, const ndn::Name& query) {
      return data.getFullName() < query;
    });
}

/** Return the first cached full Data name that is not less than name.
 *
 * Prefer the ordered index lookup when supplied by the SDK. Retain the public
 * forward-iterator lookup for older SDKs. Hold the cache lock for the range.
 */
inline ndn::InMemoryStorage::const_iterator
imsLowerBound(const ndn::InMemoryStorage& storage, const ndn::Name& name)
{
  return imsLowerBound(storage, name, 0);
}

} // namespace ndn_service_framework::detail

#endif // NDNSF_DETAIL_IN_MEMORY_STORAGE_RANGE_HPP
