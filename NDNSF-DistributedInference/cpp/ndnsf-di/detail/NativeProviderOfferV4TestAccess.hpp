#ifndef NDNSF_DI_DETAIL_NATIVE_PROVIDER_OFFER_V4_TEST_ACCESS_HPP
#define NDNSF_DI_DETAIL_NATIVE_PROVIDER_OFFER_V4_TEST_ACCESS_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/ProviderResourceProbe.hpp"

namespace ndnsf::di::detail {

/** Build the exact V4 resource row the offer would publish.
 *
 * Test-only: production callers reach this row through the signed ACK, which
 * needs a full Core exchange to exercise. The row shape is the contract under
 * test, so exposing it here keeps the assertion on the real serializer.
 */
NativeJson
nativeProviderResourceRowForTest(const ProviderResourceSnapshot& resources);

/** Run the same row validation the reader applies to a received offer. */
void
validateNativeProviderResourceRowForTest(const NativeJson& row);

} // namespace ndnsf::di::detail

#endif // NDNSF_DI_DETAIL_NATIVE_PROVIDER_OFFER_V4_TEST_ACCESS_HPP
