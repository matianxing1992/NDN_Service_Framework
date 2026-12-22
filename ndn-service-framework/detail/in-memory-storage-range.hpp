#ifndef NDNSF_DETAIL_IN_MEMORY_STORAGE_RANGE_HPP
#define NDNSF_DETAIL_IN_MEMORY_STORAGE_RANGE_HPP

#include <ndn-cxx/ims/in-memory-storage.hpp>

#include <algorithm>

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

} // namespace ndn_service_framework::detail

#endif // NDNSF_DETAIL_IN_MEMORY_STORAGE_RANGE_HPP
