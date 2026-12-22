#pragma once

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeExecutionPlanJson.hpp"
#include <boost/property_tree/ptree_fwd.hpp>
#include <optional>
#include <string_view>

namespace ndnsf::di {
NativeJson nativeAssemblyJson(const NativeSelectionRoleV3& role);
// Compare the exact encoded fields without rebuilding a full role JSON object.
bool nativeAssemblyJsonMatches(const NativeSelectionRoleV3& role, const NativeJson& value);
NativeJson nativeDependenciesJson(const std::vector<NativeDependencySpec>& dependencies);
NativeJson nativeGenerationJson(const NativeGenerationExecutionContractV1& generation);
/** Materialize an already authorized role endpoint without changing its wire identity. */
DependencyEdge
projectTensorEndpoint(const NativeTensorEndpointV3& endpoint, std::string scope,
                      std::string producer);

NativeJson nativeEndpointJson(const NativeTensorEndpointV3& endpoint);
NativeJson nativeDataflowJson(const NativeRoleDataflowContractV3& dataflow);
/** Validate the complete current flow, including its compact recipe commitment. */
void
validateNativeRoleDataflowContractV3(const NativeRoleDataflowContractV3& dataflow);
NativeJson nativeDeviceBindingJson(const NativeDeviceBindingV3& binding);
void validateNativeAssembly(const NativeSelectionRoleV3& role);
/** Validate a GGUF role before placement binds its physical device. */
void validateNativePreparedGgufAssembly(const NativeSelectionRoleV3& role);
/** Verify that the selected recipe authorizes exactly the canonical CALL cuts. */
void validateNativeOnnxEntrySelection(const NativeExecutionPlan& plan,
                                      const NativeSelectionRoleV3& role);
/** Check Qwen rank membership and authenticate the original recipe before assembly. */
void
validateNativeQwenTensorAssembly(const NativeSelectionRoleV3& role,
                                 const std::vector<NativeStageLayout>& stages);
/** Check request-local automatic metadata before decoding or cache use.
 * Source-envelope reconstruction and object admission remain with the adapter. */
void validateNativeAutomaticSelectionBinding(const NativeSelectionProjectionV3& projection);
namespace detail {
/** Stable identity of the selected role's sealed entry and step bindings. */
std::string nativeRoleStepContractDigest(const NativeExecutionPlan& plan, std::string_view role);
/** One serial role direction. Only the operation index changes.
 * Each projection returns a fully owned, fresh edge.
 */
class TensorEndpointSeries
{
public:
  explicit TensorEndpointSeries(NativeTensorEndpointV3 endpoint);

  /** Prepare the next local projection without issuing a read or publication.
   * The next project() must consume this exact index before another prepare().
   */
  void
  prepare(std::uint64_t operationIndex);

  DependencyEdge
  project(std::uint64_t operationIndex);

private:
  NativeTensorEndpointV3 m_endpoint;
  NativeJson m_manifest;
  NativeJson m_identity;
  std::shared_ptr<const TensorBundleNaming> m_bundle;
  std::optional<DependencyEdge> m_prepared;
};

NativeJson
tensorEndpointIdentity(const NativeTensorEndpointV3& endpoint);

std::string
tensorEndpointDigest(const NativeTensorEndpointV3& endpoint);

void
validateTensorNamingFields(const NativeTensorEndpointV3& endpoint);

// Reuse the complete endpoint admission contract at the naming leaf.
void validateTensorEndpointForNaming(const NativeTensorEndpointV3& endpoint);
/** Encode a complete step or port ID as a bounded public name component. */
std::string nativeTensorNamingCoordinate(const std::string& id);
// Decode a standalone SDK endpoint without the enclosing role's naming context.
NativeTensorEndpointV3 decodeStandaloneTensorEndpoint(const std::string& wire);
// Internal wire path. root must be the unchanged read_json result of this exact
// wire, owned by the caller in the same callback-free scope. Strict wire/type
// parsing and the complete public semantic decoder still run here.
NativeSelectionProjectionV3 decodeNativeSelectionProjectionV3WithLegacyTree(
  const std::string& wire, const boost::property_tree::ptree& root,
  const std::string& selectedRole);
// Internal generated-value path: canonical serialization must succeed first.
// Uses the same semantic decoder as the fully checked public wire parser.
void validateNativeSelectionProjectionV3Value(const NativeJson& value,
                                             const NativeSelectionProjectionV3& generated);
}
}
