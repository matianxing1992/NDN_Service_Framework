#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeRequestPreparation.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/native-gguf-folder.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-plan.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/native-backend-variant.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeV3Placement.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanSealer.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativeSelectionJsonValues.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/onnx/NativeOnnxAssemblyWorker.hpp"
#include "NDNSF-DistributedInference/cpp/adapters/yolo/NativeYoloMergeRunner.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/RuntimeTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/model-object-keys.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/training-bindings.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <tuple>

namespace ndnsf::di {
namespace {
bool preparationTimingEnabled()
{
  const char* value = std::getenv("NDNSF_DI_RUNTIME_TIMING");
  if (value == nullptr) return false;
  const std::string text(value);
  return !(text.empty() || text == "0" || text == "false" ||
           text == "FALSE" || text == "no" || text == "NO");
}

void logPreparationPhase(const std::string& requestId, const char* phase,
                         const std::chrono::steady_clock::time_point started)
{
  if (!preparationTimingEnabled()) return;
  try {
    const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
      std::chrono::steady_clock::now() - started).count();
    std::ostringstream record;
    record << "NDNSF_DI_NATIVE_PREPARATION_PHASE requestId=" << requestId
           << " phase=" << phase << " duration_us=" << elapsed;
    logRuntimeEvidence(record.str());
  }
  catch (...) { /* Diagnostics must never change preparation behavior. */ }
}

bool digest(const std::string& value)
{
  return value.size() == 71 && value.compare(0, 7, "sha256:") == 0 &&
    std::all_of(value.begin() + 7, value.end(), [] (char c) {
      return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    });
}

// Canonical catalog data names are absolute NDN names: a leading '/',
// non-empty components, no control characters.
bool ndnName(const std::string& value)
{
  if (value.size() < 2 || value.front() != '/') return false;
  for (std::size_t i = 0; i < value.size(); ++i) {
    const auto c = static_cast<unsigned char>(value[i]);
    if (c < 0x21 || c == 0x7f) return false;
    if (c == '/' && (i + 1 == value.size() || value[i + 1] == '/')) return false;
  }
  return true;
}

NativeJson validateRepositoryReference(const std::string& wire)
{
  if (wire.empty() || wire.size() > 1024 * 1024)
    throw std::invalid_argument("native encrypted input reference is invalid");
  NativeJson reference;
  try {
    reference = nativeParseJson(wire);
  }
  catch (const std::exception&) {
    throw std::invalid_argument("native encrypted input reference is invalid");
  }
  if (!reference.is_object() || !ndnName(reference.value("dataName", std::string{})) ||
      reference.value("encrypted", false) != true ||
      !reference.contains("plaintextSize") || !reference.at("plaintextSize").is_number_unsigned() ||
      reference.at("plaintextSize").get<std::uint64_t>() == 0 ||
      reference.value("authorizationScope", std::string{}).empty() ||
      reference.value("protectionEpoch", std::string{}).empty() ||
      reference.value("protectionEpoch", std::string{}) == "plaintext-v1" ||
      !digest(reference.value("manifestDigest", std::string{})) ||
      !digest(reference.value("ciphertextDigest", std::string{})) ||
      nativeCanonicalJson(reference) != wire) {
    throw std::invalid_argument("native encrypted input reference is invalid");
  }
  return reference;
}

bool sameModel(const NativeModelDescriptor& a, const NativeModelDescriptor& b)
{
  return a.canonicalJson() == b.canonicalJson();
}

bool isGgufPipelineModel(const NativeModelDescriptor& model)
{
  return model.modelFormat == "gguf" &&
         (model.adapterId == "deepseek-v41" || isGgufFolderAdapter(model.adapterId));
}

NativeJson publicationRoot(const NativeArtifactBinding& artifacts)
{
  const auto& wire = artifacts.canonicalManifestJson;
  // The material object index is carried by the separately fetched receipt;
  // this business root must remain small enough for authority RequestMessage
  // transport and therefore shares the 4 KiB inline grant limit.
  if (wire.empty() || wire.size() > 4 * 1024 ||
      nativePlanningDigest(wire) != artifacts.manifestDigest)
    throw std::invalid_argument("native publication business root bytes differ from the manifest digest");
  auto root = nativeParseJson(wire);
  if (!root.is_object() || root.value("schema", NativeJson{}) != "ndnsf-di-canonical-model-manifest-v1" ||
      root.value("state", NativeJson{}) != "ACTIVE" ||
      !root.contains("metadata") || !root.at("metadata").is_object())
    throw std::invalid_argument("native publication root is not an active canonical model manifest");
  return root;
}
std::optional<NativeJson> validateArtifactBinding(const NativeArtifactBinding& artifacts)
{
  const auto& sourceByRole = artifacts.sourceByRole;
  const auto& artifactDigestByRole = artifacts.artifactDigestByRole;
  const auto& manifestDigest = artifacts.manifestDigest;
  const auto& recipeDigest = artifacts.recipeDigest;
  const auto& canonicalManifestJson = artifacts.canonicalManifestJson;
  const auto& artifactNameByRole = artifacts.artifactNameByRole;
  if (sourceByRole.empty() || sourceByRole.size() != artifactDigestByRole.size() ||
      !digest(manifestDigest) || !digest(recipeDigest)) {
    throw std::invalid_argument("native artifact binding is incomplete");
  }
  for (const auto& item : sourceByRole) {
    if (item.first.empty() || item.second.empty() ||
        !digest(artifactDigestByRole.at(item.first))) {
      throw std::invalid_argument("native artifact binding role identity is invalid");
    }
    if (!ndnName(item.second)) {
      throw std::invalid_argument("native artifact binding source is not an NDN name");
    }
  }
  if (!canonicalManifestJson.empty()) {
    auto root = publicationRoot(artifacts);
    if (artifactNameByRole.size() != sourceByRole.size())
      throw std::invalid_argument("native publication stable artifact cover is incomplete");
    for (const auto& item : sourceByRole) {
      const auto stable = artifactNameByRole.find(item.first);
      if (stable == artifactNameByRole.end() || !ndnName(stable->second) ||
          item.second != sourceByRole.begin()->second)
        throw std::invalid_argument("native publication has invalid stable names or multiple root fetch names");
    }
    return root;
  }
  return std::nullopt;
}
void validatePublishedRoleBinding(
  const NativeInspectedModel& model, const std::vector<NativeSelectionRoleV3>& roles,
  const NativeArtifactBinding& artifacts, const std::optional<NativeJson>& validatedRoot)
{
  if (isGgufPipelineModel(model.descriptor)) {
    // A pre-authorized, independently pinned manifest is the authority for
    // local shards. The named metadata identity still belongs in Selection.
    const auto& keyIndex = artifacts.modelObjectKeyIndex;
    const auto& expectedSource = keyIndex ? keyIndex->ggufFolderIndexName :
                                            model.canonicalSourceName;
    if (validatedRoot || artifacts.artifactPrefetchRequired ||
        artifacts.manifestDigest != model.modelManifestDigest ||
        artifacts.ownerRecoverableObjects ||
        (keyIndex && (model.descriptor.adapterId != GGUF_CHAT_ADAPTER ||
          roles.size() != 1 || !keyIndex->storedPublication || expectedSource.empty() ||
          roles.front().layerBegin != 0 || roles.front().layerEnd != model.graph.nodes.size() ||
          !roles.front().nodeIndices.empty())) ||
        artifacts.sourceByRole.size() != roles.size() ||
        artifacts.artifactNameByRole.size() != roles.size()) {
      throw std::runtime_error("DI_GGUF_PIPELINE_ARTIFACT_BINDING_MISMATCH");
    }
    for (const auto& role : roles) {
      const auto source = artifacts.sourceByRole.find(role.selectedRole);
      const auto artifact = artifacts.artifactDigestByRole.find(role.selectedRole);
      const auto stable = artifacts.artifactNameByRole.find(role.selectedRole);
      if (source == artifacts.sourceByRole.end() || source->second != expectedSource ||
          stable == artifacts.artifactNameByRole.end() || stable->second != source->second ||
          artifact == artifacts.artifactDigestByRole.end() || artifact->second != role.artifactDigest)
        throw std::runtime_error("DI_GGUF_PIPELINE_ARTIFACT_BINDING_MISMATCH");
    }
    return;
  }
  if (!validatedRoot) {
    if (artifacts.manifestDigest != model.modelManifestDigest)
      throw std::runtime_error("DI_NATIVE_ARTIFACT_BINDING_MISMATCH");
    return;
  }
  // Reuse the owned root from the complete validation above; no callback or
  // mutation occurs between validation and this binding.
  const auto& root = *validatedRoot;
  const auto& metadata = root.at("metadata");
  const bool materialBacked = metadata.value("materialBacked", false) ||
    metadata.contains("materialManifestDataName");
  const auto sourceName = metadata.value("canonicalSourceDataName", NativeJson{});
  const auto sourceBytes = metadata.value("canonicalSourceBytes", NativeJson{});
  if (root.value("modelIdentityDigest", NativeJson{}) != model.descriptor.contentDigest ||
      (root.contains("modelSemanticIdentityDigest") &&
       root.at("modelSemanticIdentityDigest") != model.descriptor.modelDigest()) ||
      root.value("modelName", NativeJson{}) != model.descriptor.modelName ||
      metadata.value("canonicalSourceDigest", NativeJson{}) != model.canonicalSourceDigest ||
      (!materialBacked && (!sourceName.is_string() || !ndnName(sourceName.get<std::string>()))) ||
      (materialBacked && sourceName.is_string() && !ndnName(sourceName.get<std::string>())) ||
      !model.canonicalSourceBytes ||
      !sourceBytes.is_number_unsigned() || sourceBytes != NativeJson(model.canonicalSourceBytes))
    throw std::invalid_argument("native published root differs from inspected model source");
  if (metadata.contains("packageManifestDigest") &&
      metadata.at("packageManifestDigest") != model.modelManifestDigest)
    throw std::invalid_argument("native published root differs from inspected package manifest");
  const bool hasInitializer = metadata.contains("canonicalInitializerDataName") ||
    metadata.contains("canonicalInitializerObjectDigest") || metadata.contains("canonicalInitializerBytes");
  if (hasInitializer || model.canonicalInitializerBytes || !model.canonicalInitializerObjectDigest.empty()) {
    const auto name = metadata.value("canonicalInitializerDataName", NativeJson{});
    const auto size = metadata.value("canonicalInitializerBytes", NativeJson{});
    if (!model.canonicalInitializerBytes || !digest(model.canonicalInitializerObjectDigest) ||
        (!materialBacked && (!name.is_string() || !ndnName(name.get<std::string>()))) ||
        (materialBacked && !name.is_null() &&
          (!name.is_string() || !ndnName(name.get<std::string>()))) ||
        metadata.value("canonicalInitializerObjectDigest", NativeJson{}) != model.canonicalInitializerObjectDigest ||
        !size.is_number_unsigned() || size != NativeJson(model.canonicalInitializerBytes))
      throw std::invalid_argument("native published root differs from inspected initializer object");
  }
  if (artifacts.sourceByRole.size() != roles.size())
    throw std::invalid_argument("native published root has a foreign role cover");
  for (const auto& role : roles) {
    const auto artifact = artifacts.artifactDigestByRole.find(role.selectedRole);
    if (root.value("artifactProfileDigest", NativeJson{}) != role.artifactProfileDigest ||
        artifact == artifacts.artifactDigestByRole.end() || artifact->second != role.artifactDigest ||
        (role.mergeKind != "NATIVE_POSTPROCESS" &&
          (model.canonicalSourceBytes > role.maxSourceBytes || model.canonicalInitializerBytes > role.maxSourceBytes)))
      throw std::invalid_argument("native published root differs from the selected role contract");
  }
}

std::vector<NativeSelectionRoleV3> bindPublishedRoleCertificates(
  const NativeInspectedModel& model, const std::vector<NativeSelectionRoleV3>& roles,
  const NativeArtifactBinding& artifacts)
{
  const auto validatedRoot = validateArtifactBinding(artifacts);
  validatePublishedRoleBinding(model, roles, artifacts, validatedRoot);
  auto certified = roles;
  if (validatedRoot) {
    for (auto& role : certified) {
      // Only the business-root certificate changes; all publication checks
      // above precede the same final certificate construction as before.
      role.modelManifestDigest = artifacts.manifestDigest;
      if (role.mergeKind != "NATIVE_POSTPROCESS")
        role.recipeDigest = nativePlanningDigest(canonicalNativeOnnxRecipeJson(role));
    }
  }
  return certified;
}

} // namespace

void NativePreparedInput::validate() const
{
  expectedModel.validate();
  if (modelName != expectedModel.modelName || modelDigest != expectedModel.contentDigest ||
      adapterId != expectedModel.adapterId || adapterVersion != expectedModel.adapterVersion)
    throw std::invalid_argument("prepared input model binding is inconsistent");
  if (modelName.empty() || !digest(modelDigest) || taskName.empty() ||
      !digest(inputSchemaDigest) || !digest(optionsSchemaDigest) ||
      adapterId.empty() || adapterVersion.empty() || !encoded ||
      deadline <= std::chrono::steady_clock::now()) {
    throw std::invalid_argument("native prepared input is incomplete");
  }
  if (repositoryReference.empty()) {
    if (payload.empty())
      throw std::invalid_argument("native prepared input is incomplete");
  }
  else {
    if (!payload.empty())
      throw std::invalid_argument("native prepared input mixes inline payload and repository reference");
    validateRepositoryReference(repositoryReference);
  }
}

void NativeInspectedModel::validate() const
{
  descriptor.validate();
  graph.validate(descriptor);
  if (!ndnName(canonicalSourceName) || !digest(canonicalSourceDigest) ||
      !digest(modelManifestDigest) || !digest(canonicalGraphDigest)) {
    throw std::invalid_argument("native inspected model source identity is incomplete");
  }
  if (canonicalInitializerBytes != 0 &&
      (!digest(canonicalInitializerObjectDigest) || !digest(canonicalInitializerDigest))) {
    throw std::invalid_argument("native inspected model initializer identity is incomplete");
  }
}

void NativeArtifactBinding::validate() const
{
  (void)validateArtifactBinding(*this);
}

void NativeRequestControl::requireActive() const
{
  if (requestId.empty() || attempt == 0 || deadline <= std::chrono::steady_clock::now() ||
      (cancelled && cancelled())) {
    throw std::runtime_error("DI_NATIVE_REQUEST_CANCELLED_OR_EXPIRED");
  }
}

NativeRequestPreparation::NativeRequestPreparation(
  std::shared_ptr<const NativeAdapterRegistry> adapters, InspectPort inspect,
  ArtifactPort artifacts, RolePort roles)
  : m_adapters(std::move(adapters)), m_inspect(std::move(inspect)),
    m_artifacts(std::move(artifacts)), m_roles(std::move(roles))
{
  if (!m_adapters) throw std::invalid_argument("native preparation requires adapter registry");
}

NativeRequestPreparation::NativeRequestPreparation(
  std::shared_ptr<const NativeAdapterRegistry> adapters, OwnedInspectPort inspect,
  ArtifactPort artifacts, RolePort roles, OwnedInspectionTag)
  : NativeRequestPreparation(std::move(adapters), InspectPort{},
                             std::move(artifacts), std::move(roles))
{
  m_ownedInspect = std::move(inspect);
}

NativePreparedInput NativeRequestPreparation::prepareInput(
  const NativeModelDescriptor& model, std::string taskName,
  std::string inputSchemaDigest, std::string optionsSchemaDigest,
  std::vector<std::uint8_t> payload, std::string repositoryReference,
  std::chrono::steady_clock::time_point deadline) const
{
  model.validate();
  if (taskName.empty() || !digest(inputSchemaDigest) || !digest(optionsSchemaDigest) ||
      (payload.empty() && repositoryReference.empty()) ||
      (!payload.empty() && !repositoryReference.empty())) {
    throw std::invalid_argument("native application input is invalid");
  }
  auto adapter = m_adapters->find(model.adapterId);
  if (!adapter || adapter->adapterVersion() != model.adapterVersion) {
    throw std::invalid_argument("native model adapter is unavailable");
  }
  if (deadline <= std::chrono::steady_clock::now()) {
    throw std::runtime_error("DI_NATIVE_REQUEST_DEADLINE_EXPIRED");
  }
  std::vector<std::uint8_t> encoded;
  if (!repositoryReference.empty()) {
    validateRepositoryReference(repositoryReference);
  }
  else {
    encoded = adapter->encodeInput(payload);
    if (encoded.empty()) throw std::runtime_error("DI_NATIVE_INPUT_ENCODING_EMPTY");
  }
  NativePreparedInput result{model.modelName, model.contentDigest, std::move(taskName),
                             std::move(inputSchemaDigest),
                             std::move(optionsSchemaDigest), std::move(encoded),
                             std::move(repositoryReference),
                             deadline, model.adapterId, model.adapterVersion, true, model};
  result.validate();
  return result;
}

NativeInspectedModel NativeRequestPreparation::inspectModel(
  const NativePreparedInput& input) const
{
  return *inspectModelSharedImpl(input, false);
}

std::shared_ptr<const NativeInspectedModel> NativeRequestPreparation::inspectModelShared(
  const NativePreparedInput& input) const
{
  return inspectModelSharedImpl(input, true);
}

std::shared_ptr<const NativeInspectedModel> NativeRequestPreparation::inspectModelSharedImpl(
  const NativePreparedInput& input, bool reuseOwned) const
{
  input.validate();
  auto adapter = m_adapters->find(input.adapterId);
  if (!adapter) throw std::invalid_argument("native model adapter is unavailable");
  auto descriptor = adapter->inspect(input.modelName, input.modelDigest);
  descriptor.validate();
  if (descriptor.adapterId != input.adapterId || descriptor.adapterVersion != input.adapterVersion) {
    throw std::runtime_error("DI_NATIVE_MODEL_ADAPTER_IDENTITY_MISMATCH");
  }
  if (!sameModel(descriptor, input.expectedModel))
    throw std::runtime_error("DI_NATIVE_MODEL_INSPECTION_BINDING_MISMATCH");
  if (!m_inspect && !m_ownedInspect)
    throw std::runtime_error("DI_NATIVE_MODEL_GRAPH_PORT_NOT_CONFIGURED");
  auto result = m_ownedInspect ? m_ownedInspect(input, descriptor)
    : std::make_shared<const NativeInspectedModel>(m_inspect(input, descriptor));
  input.validate(); // A late inspection cannot extend the request deadline.
  if (!result) throw std::runtime_error("DI_NATIVE_MODEL_GRAPH_PORT_NOT_CONFIGURED");
  // Only the private catalog port can supply a constructor-validated const
  // owner. Public value inspection and custom ports keep the full check.
  if (!reuseOwned || !m_ownedInspect) result->validate();
  if (!sameModel(result->descriptor, input.expectedModel))
    throw std::runtime_error("DI_NATIVE_MODEL_INSPECTION_BINDING_MISMATCH");
  return result;
}

std::vector<NativeSelectionRoleV3> NativeRequestPreparation::prepareRoles(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const NativeRequestControl& control) const
{
  model.validate();
  control.requireActive();
  candidate.validate(model.graph);
  if (!sameModel(candidate.model, model.descriptor))
    throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
  if (!m_roles) throw std::runtime_error("DI_NATIVE_ROLE_PORT_NOT_CONFIGURED");
  auto result = m_roles(model, candidate, control);
  control.requireActive();
  validateRoles(model, candidate, result);
  std::sort(result.begin(), result.end(), [](const auto& a, const auto& b) {
    return std::tie(a.role, a.rank) < std::tie(b.role, b.rank);
  });
  return result;
}


void NativeRequestPreparation::validateRoles(const NativeInspectedModel& model,
  const NativeSplitCandidate& candidate, const std::vector<NativeSelectionRoleV3>& roles)
{
  model.validate();
  validateRolesForValidatedModel(model, candidate, roles);
}

bool NativeRequestPreparation::ownsInspectedModel(const NativeInspectedModel& model) const
{
  const auto* owner = m_ownedInspect.target<OwnedInspection>();
  return owner && owner->owns && owner->owns(model);
}

void NativeRequestPreparation::validateRolesForValidatedModel(const NativeInspectedModel& model,
  const NativeSplitCandidate& candidate, const std::vector<NativeSelectionRoleV3>& roles)
{
  // The caller checked this graph in the current section, or proved identity
  // with the catalog's immutable owner. Candidate and role checks always run.
  candidate.validateImpl(model.graph, true);
  if (!sameModel(candidate.model, model.descriptor))
    throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
  validateRoleBindingsForCheckedCandidate(model, candidate, roles);
}

void NativeRequestPreparation::validateRoleBindingsForCheckedCandidate(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles)
{
  if (const auto& training = candidate.executionPlan.training) {
    // A training candidate has no step template and no inference egress: every role is
    // one rank-zero full replica of the same canonical graph, bound to the sealed
    // training template. Only the shared identity, material and resource checks apply.
    if (roles.size() != training->spec.replicas)
      throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
    try {
      const detail::TrainingRoleBindings bindings(*training);
      for (const auto& role : roles) {
        if (!role.trainingBinding)
          throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
        bindings.validate(*role.trainingBinding, role.role);
      }
    }
    catch (const std::invalid_argument&) {
      throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
    }
    const auto sameContracts = [] (const auto& left, const auto& right) {
      return left.size() == right.size() &&
        std::equal(left.begin(), left.end(), right.begin(),
          [] (const auto& a, const auto& b) {
            return a.name == b.name && a.dtype == b.dtype && a.shape == b.shape;
          });
    };
    constexpr std::uint64_t mib = 1024 * 1024;
    std::set<std::string> seen;
    const NativeSelectionRoleV3* reference = nullptr;
    for (const auto& role : roles) {
      if (role.rank != 0 || !seen.insert(role.role).second ||
          role.role != role.selectedRole || role.roleKind != "COMPONENT_SET" ||
          role.layerBegin != 0 || role.layerEnd != 0)
        throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
      // No inference-only projection may reach a training replica.
      if (!role.mergeKind.empty() || !role.postprocessIdentity.empty() ||
          !role.postprocessOutputName.empty() || role.postprocessConfidenceThreshold != 0.0 ||
          !role.postprocessSort.empty() || !role.automaticContractDigest.empty() ||
          !role.tensorShardV1.empty() || role.tensorParallelDegree != 0 ||
          role.tensorParallelRank != 0 || !role.sourceTransformV1.empty() ||
          !role.ggufMaterialIndexDigest.empty())
        throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
      if (role.graphDigest != model.canonicalGraphDigest ||
          role.modelManifestDigest != model.modelManifestDigest ||
          role.adapterId != model.descriptor.adapterId ||
          role.adapterVersion != model.descriptor.adapterVersion ||
          !digest(role.recipeDigest) || !digest(role.artifactProfileDigest) ||
          !digest(role.adapterDescriptorDigest) || role.protectionEpoch.empty() ||
          !digest(role.canonicalInitializerDigest) || !digest(role.assemblerDescriptorDigest) ||
          role.backendAbi.empty() || role.precision.empty() || !role.maxSourceBytes ||
          !role.maxAssembledBytes || !role.maxNodes)
        throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
      // The declared cover must be the whole canonical node set: dense ordinals from
      // zero. The absolute source node count is owned by the role preparer, which
      // checks the declared cover against the frozen canonical graph.
      if (role.nodeIndices.empty() || role.expectedInputs.empty() || role.expectedOutputs.empty())
        throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
      for (std::size_t index = 0; index < role.nodeIndices.size(); ++index) {
        if (role.nodeIndices[index] != index || role.nodeIndices[index] >= role.maxNodes)
          throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
      }
      if (!reference) {
        reference = &role;
      }
      else if (!sameContracts(role.expectedInputs, reference->expectedInputs) ||
               !sameContracts(role.expectedOutputs, reference->expectedOutputs) ||
               role.nodeIndices != reference->nodeIndices) {
        throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
      }
      const auto artifacts = candidate.artifactsByRole.find(role.role);
      if (artifacts == candidate.artifactsByRole.end() || artifacts->second.empty() ||
          role.artifactDigest != artifacts->second.front())
        throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
      const auto requirement = candidate.requirementsByRole.find(role.role);
      if (requirement == candidate.requirementsByRole.end())
        throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
      const auto peak = requirement->second.estimatedPeakGpuMemoryBytes();
      if (!peak) throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH: unknown runtime peak");
      const auto requiredMb = *peak / mib + (*peak % mib != 0);
      if (role.requiredDeviceMemoryMb < requiredMb)
        throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
      const auto& backends = requirement->second.backends;
      if (std::none_of(backends.begin(), backends.end(), [&] (const auto& backend) {
            return matchesNativeBackendVariant(backend, role.backend);
          }))
        throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
    }
    return;
  }
  const bool gguf = isGgufPipelineModel(model.descriptor);
  if (gguf && (candidate.executionPlan.modelFormat != "gguf" ||
               model.canonicalGraphDigest != model.graph.graphDigest)) {
    throw std::runtime_error("DI_GGUF_PIPELINE_ROLE_BINDING_MISMATCH");
  }
  const auto adapterDigest = gguf ? model.descriptor.adapter.descriptorDigest() : std::string{};
  std::set<std::pair<std::string, std::uint64_t>> expected;
  for (const auto& role : candidate.executionPlan.roles) {
    const auto degree = candidate.tensorDegreesByRole.find(role);
    const auto count = degree == candidate.tensorDegreesByRole.end() ? 1 : degree->second;
    if (!count || count > 1024)
      throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
    for (std::uint64_t rank = 0; rank < count; ++rank) expected.emplace(role, rank);
  }
  if (roles.size() != expected.size()) throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
  const auto postprocessing = nativeParseJson(candidate.postprocessingJson);
  for (const auto& role : roles) {
    validateNativeOnnxEntrySelection(candidate.executionPlan, role);
    // The candidate, not an independently supplied role, owns postprocessing.
    // Keep the maintained egress-only projection for both ONNX and native merge.
    const bool egress = role.role == candidate.resultEgressRole;
    const bool nativeMerge = egress && candidate.mergeKind == "NATIVE_POSTPROCESS";
    if (role.mergeKind != (egress ? candidate.mergeKind : "") ||
        role.postprocessIdentity != (egress ? postprocessing.value("identity", std::string{}) : "") ||
        role.postprocessOutputName != (egress ? postprocessing.value("outputName", std::string{}) : "") ||
        role.postprocessConfidenceThreshold != (egress ? postprocessing.value("confidenceThreshold", 0.0) : 0.0) ||
        role.postprocessSort != (egress ? postprocessing.value("sort", std::string{}) : ""))
      throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
    if (nativeMerge &&
        role.postprocessIdentity == NATIVE_YOLO_POSTPROCESS_ONE2ONE_IDENTITY) {
      // The candidate declares the dependency order through the splitter
      // postprocessing object; the signed role boundary must reproduce it
      // exactly. This is the admission check, not a name/shape inference.
      bool ordered = false;
      try {
        const auto admitted = nativeYoloOrderedPostprocessInputs(
          role.postprocessIdentity, postprocessing, role.expectedInputs);
        ordered = admitted.size() == role.expectedInputs.size() &&
          std::equal(admitted.begin(), admitted.end(), role.expectedInputs.begin(),
            [] (const auto& left, const auto& right) {
              return left.name == right.name;
            });
      }
      catch (const std::invalid_argument&) {
        ordered = false;
      }
      if (!ordered) throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
    }
    if (!expected.erase({role.role, role.rank}) || role.graphDigest != model.canonicalGraphDigest ||
        role.modelManifestDigest != model.modelManifestDigest ||
        role.adapterId != model.descriptor.adapterId || role.adapterVersion != model.descriptor.adapterVersion ||
        !digest(role.recipeDigest) || !digest(role.artifactProfileDigest) ||
        !digest(role.adapterDescriptorDigest) || role.protectionEpoch.empty())
      throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
    if (gguf) {
      if (role.ggufMaterialIndexDigest != model.canonicalSourceDigest ||
          role.adapterDescriptorDigest != adapterDigest || role.role != role.selectedRole ||
          role.protectionEpoch == "plaintext-v1" || role.materializedRole ||
          role.layerEnd > model.graph.nodes.size())
        throw std::runtime_error("DI_GGUF_PIPELINE_ROLE_BINDING_MISMATCH");
      validateNativePreparedGgufAssembly(role);
      // The GGUF planning graph has one node per decoder layer. Check both
      // sides of the interval so it cannot omit or include another stage's layer.
      for (const auto& node : model.graph.nodes) {
        const bool inRange = role.layerBegin <= node.ordinal && node.ordinal < role.layerEnd;
        if ((candidate.nodeRoles.at(node.id) == role.role) != inRange)
          throw std::runtime_error("DI_GGUF_PIPELINE_ROLE_RANGE_MISMATCH");
      }
    }
    else if (!role.ggufMaterialIndexDigest.empty() || role.nodeIndices.empty() ||
             (!nativeMerge && (!digest(role.canonicalInitializerDigest) ||
               !digest(role.assemblerDescriptorDigest) || role.backendAbi.empty() ||
               role.precision.empty() || !role.maxSourceBytes || !role.maxAssembledBytes ||
               !role.maxNodes))) {
      throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
    }
    const auto specific = candidate.rankArtifactDigestsByRole.find(role.role);
    const auto& artifacts = specific == candidate.rankArtifactDigestsByRole.end()
      ? candidate.artifactsByRole.at(role.role) : specific->second;
    if (role.rank >= artifacts.size() || role.artifactDigest != artifacts[role.rank])
      throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
    const auto& backends = candidate.requirementsByRole.at(role.role).backends;
    const auto& budget = candidate.requirementsByRole.at(role.role);
    const auto peak = budget.estimatedPeakGpuMemoryBytes();
    if (!peak) throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH: unknown runtime peak");
    constexpr std::uint64_t mib = 1024 * 1024;
    const auto requiredMb = *peak / mib + (*peak % mib != 0);
    if (role.requiredDeviceMemoryMb < requiredMb)
      throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
    if (std::none_of(backends.begin(), backends.end(), [&](const auto& backend) {
          return matchesNativeBackendVariant(backend, role.backend);
        }) || std::any_of(role.nodeIndices.begin(), role.nodeIndices.end(), [&](auto index) {
          // ONNX source indices and semantic planning ordinals are different
          // coordinate spaces. The source owner/assembler checks actual cover.
          return index >= (nativeMerge ? model.graph.nodes.size() : role.maxNodes);
        })) throw std::runtime_error("DI_NATIVE_ROLE_BINDING_MISMATCH");
  }
}

NativeArtifactBinding NativeRequestPreparation::ensureArtifacts(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const NativeRolePlacementProposalV3& proposal,
  const NativeRequestControl& control) const
{
  const auto validationStarted = std::chrono::steady_clock::now();
  const bool ownedModel = ownsInspectedModel(model);
  if (!ownedModel) model.validate();
  logPreparationPhase(control.requestId,
    ownedModel ? "ensure_model_owner_hit" : "ensure_model_validation", validationStarted);
  control.requireActive();
  // Publication must be driven by the placement of this very request/attempt
  // over the inspected model; a stale or foreign proposal must never reach
  // the catalog port.
  const auto& context = proposal.context;
  const auto nowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count();
  if (context.requestId != control.requestId || context.attempt != control.attempt ||
      context.modelDigest != model.descriptor.intentDigest() ||
      context.graphDigest != model.graph.graphDigest || context.serviceName.empty() ||
      nowMs < 0 || context.deadlineMs <= static_cast<std::uint64_t>(nowMs) ||
      !digest(proposal.ackClosedDigest)) {
    throw std::runtime_error("DI_NATIVE_ARTIFACT_BINDING_MISMATCH");
  }
  const auto& roles = proposal.roles;
  std::set<std::string> selected;
  for (const auto& role : roles) selected.insert(role.selectedRole);
  if (roles.empty() || selected.size() != roles.size() ||
      proposal.providerByRole.size() != roles.size()) {
    throw std::runtime_error("DI_NATIVE_ARTIFACT_BINDING_MISMATCH");
  }
  proposal.strategy.validate();
  // The same graph was checked at entry or belongs to the immutable catalog
  // owner. Retain every current candidate and role binding check.
  validateRolesForValidatedModel(model, candidate, roles);
  logPreparationPhase(control.requestId, "ensure_binding_validation", validationStarted);
  for (const auto& role : roles) {
    validateNativeAssembly(role);
    const auto explicitDegree = candidate.tensorDegreesByRole.find(role.role);
    const auto degree = explicitDegree == candidate.tensorDegreesByRole.end()
      ? 1 : explicitDegree->second;
    const auto key = degree == 1 ? role.role : role.role + "#" + std::to_string(role.rank);
    const auto assignment = proposal.providerByRole.find(key);
    if (role.selectedRole != key || assignment == proposal.providerByRole.end() ||
        assignment->second.empty())
      throw std::runtime_error("DI_NATIVE_ARTIFACT_BINDING_MISMATCH");
    const auto offer = proposal.offerDigestByProvider.find(assignment->second);
    if (offer == proposal.offerDigestByProvider.end() || !digest(offer->second))
      throw std::runtime_error("DI_NATIVE_ARTIFACT_BINDING_MISMATCH");
  }
  std::set<std::string> assignedProviders;
  for (const auto& item : proposal.providerByRole) assignedProviders.insert(item.second);
  if (assignedProviders.size() != proposal.offerDigestByProvider.size())
    throw std::runtime_error("DI_NATIVE_ARTIFACT_BINDING_MISMATCH");
  // The requester validates placement against admitted observations before
  // this call. Publication receives only the checked candidate/role contract;
  // publishing canonical objects never authorizes a Provider to execute.
  if (!m_artifacts) throw std::runtime_error("DI_NATIVE_ARTIFACT_PORT_NOT_CONFIGURED");
  control.requireActive();
  const auto portStarted = std::chrono::steady_clock::now();
  auto result = m_artifacts(model, candidate, roles, control);
  logPreparationPhase(control.requestId, "ensure_artifact_port", portStarted);
  control.requireActive();
  const auto certificateStarted = std::chrono::steady_clock::now();
  const auto validatedRoot = validateArtifactBinding(result);
  // The binding must cover exactly the roles the placed plan requires: a
  // missing role leaves a provider unassemblable, an extra role would smuggle
  // provider-side assembly into requester preparation.
  if (result.sourceByRole.size() != roles.size()) {
    throw std::runtime_error("DI_NATIVE_ARTIFACT_BINDING_MISMATCH");
  }
  for (const auto& role : roles) {
    const auto artifact = result.artifactDigestByRole.find(role.selectedRole);
    if (result.sourceByRole.find(role.selectedRole) == result.sourceByRole.end() ||
        artifact == result.artifactDigestByRole.end() || artifact->second != role.artifactDigest) {
      throw std::runtime_error("DI_NATIVE_ARTIFACT_BINDING_MISMATCH");
    }
  }
  result.requestId = control.requestId;
  result.attempt = control.attempt;
  result.modelDigest = model.descriptor.contentDigest;
  result.graphDigest = model.graph.graphDigest;
  result.canonicalGraphDigest = model.canonicalGraphDigest;
  // The publication callback may have changed aliased planning inputs. Keep
  // this full post-callback validation, then check the owned binding/root
  // without constructing certificates that this caller would discard.
  if (ownedModel) validateRolesForValidatedModel(model, candidate, roles);
  else validateRoles(model, candidate, roles);
  validatePublishedRoleBinding(model, roles, result, validatedRoot);
  logPreparationPhase(control.requestId, "ensure_binding_certificate", certificateStarted);
  return result;
}

std::vector<NativeSelectionRoleV3> NativeRequestPreparation::bindPublishedRoles(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles, const NativeArtifactBinding& artifacts)
{
  validateRoles(model, candidate, roles);
  return bindPublishedRoleCertificates(model, roles, artifacts);
}

std::vector<NativeSelectionRoleV3>
NativeRequestPreparation::bindPublishedRolesForCheckedCandidate(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles, const NativeArtifactBinding& artifacts)
{
  validateRoleBindingsForCheckedCandidate(model, candidate, roles);
  return bindPublishedRoleCertificates(model, roles, artifacts);
}

bool NativeRequestPreparation::canReusePublishedRolesForCheckedCandidate(
  const NativeInspectedModel& model, const NativeSplitCandidate& candidate,
  const std::vector<NativeSelectionRoleV3>& roles, const NativeArtifactBinding& artifacts,
  const NativeFixedPlacementCoreV1& fixed)
{
  validateRoleBindingsForCheckedCandidate(model, candidate, roles);
  const auto root = validateArtifactBinding(artifacts);
  validatePublishedRoleBinding(model, roles, artifacts, root);
  if (roles.size() != fixed.roles().size() || (root && !fixed.canonicalRecipes())) return false;
  for (const auto& role : roles) {
    const auto found = fixed.roles().find(role.selectedRole);
    if (found == fixed.roles().end() || role.materializedRole != found->second.materializedRole ||
        found->second.modelManifestDigest != artifacts.manifestDigest ||
        !nativeSelectionRoleContractsEqualExceptCertificatesV3(role, found->second,
          root.has_value(), root.has_value() && role.mergeKind != "NATIVE_POSTPROCESS")) return false;
  }
  return true;
}

} // namespace ndnsf::di
