#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeArtifactPolicyAuthority.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeBoundedTime.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativePlanning.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/NativePhaseTiming.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/conflict-permit-authority.hpp"
#include "NDNSF-DistributedInference/cpp/ndnsf-di/detail/deployment-readiness.hpp"
#include "ndn-service-framework/CertificatePublisher.hpp"
#include "ndn-service-framework/ServiceProvider.hpp"
#include "ndn-service-framework/controller-certificate.hpp"

#include <ndn-cxx/face.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/key-params.hpp>
#include <ndn-cxx/util/io.hpp>
#include <ndn-cxx/util/random.hpp>

#include <openssl/evp.h>
#include <openssl/pem.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

using namespace ndnsf::di;
volatile std::sig_atomic_t interrupted = 0;

void
onSignal(int)
{
  interrupted = 1;
}

std::string
readText(const std::filesystem::path& path, std::uint64_t limit)
{
  std::ifstream input(path, std::ios::binary | std::ios::ate);
  if (!input) throw std::runtime_error("authority file is unavailable: " + path.string());
  const auto size = input.tellg();
  if (size < 0 || static_cast<std::uint64_t>(size) > limit)
    throw std::runtime_error("authority file exceeds configured limit: " + path.string());
  std::string value(static_cast<std::size_t>(size), '\0');
  input.seekg(0);
  if (!value.empty() && !input.read(value.data(), value.size()))
    throw std::runtime_error("authority file read failed: " + path.string());
  return value;
}

std::shared_ptr<EVP_PKEY>
loadKey(const std::filesystem::path& path, bool privateKey)
{
  auto bytes = readText(path, 65536);
  std::unique_ptr<BIO, decltype(&BIO_free)> bio(
    BIO_new_mem_buf(bytes.data(), static_cast<int>(bytes.size())), BIO_free);
  EVP_PKEY* raw = bio == nullptr ? nullptr :
    (privateKey ? PEM_read_bio_PrivateKey(bio.get(), nullptr, nullptr, nullptr) :
                  PEM_read_bio_PUBKEY(bio.get(), nullptr, nullptr, nullptr));
  if (!bytes.empty()) OPENSSL_cleanse(bytes.data(), bytes.size());
  if (raw == nullptr) throw std::runtime_error("authority key could not be loaded: " + path.string());
  return {raw, EVP_PKEY_free};
}

ndn::security::Certificate
getOrCreateIdentity(ndn::security::KeyChain& keyChain, const ndn::Name& identity)
{
  try {
    return keyChain.getPib().getIdentity(identity).getDefaultKey().getDefaultCertificate();
  }
  catch (const std::exception&) {
    return keyChain.createIdentity(identity, ndn::RsaKeyParams(2048))
      .getDefaultKey().getDefaultCertificate();
  }
}

ndn::security::Certificate
loadControllerCertificate(const ndn::Name& controller, ndn::security::KeyChain& keyChain)
{
  return ndn_service_framework::loadControllerCertificate(
    keyChain, controller, std::getenv("NDNSF_CONTROLLER_CERT_FILE"));
}

std::uint64_t
nowMs()
{
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
    std::chrono::system_clock::now().time_since_epoch()).count());
}

ndn::Buffer
buffer(const std::string& value)
{
  return ndn::Buffer(reinterpret_cast<const std::uint8_t*>(value.data()), value.size());
}

std::string
bufferText(const ndn::Buffer& value)
{
  return std::string(reinterpret_cast<const char*>(value.data()), value.size());
}

void
usage(const char* program)
{
  std::cerr << "usage: " << program << " --config FILE\n"
            << "config schema: ndnsf-di-native-authority-v1 or ndnsf-di-conflict-authority-v1\n";
}

void
reserveAuthorityBoot(const NativeJson& config, const std::filesystem::path& base,
                     const std::string& identity)
{
  const auto directory = base / config.at("boot_state_dir").get<std::string>();
  const auto boot = nativeCanonicalJson(NativeJson::array({
    config.at("scope"), identity, config.at("epoch"), config.at("boot_epoch")}));
  const auto marker = nativePlanningDigest(boot).substr(7);
  const int fd = ::open(directory.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    throw std::system_error(errno, std::generic_category(), "open conflict authority boot state");
  const auto created = ::mkdirat(fd, marker.c_str(), 0700);
  const int markError = created < 0 ? errno : (::fsync(fd) < 0 ? errno : 0);
  ::close(fd);
  if (markError == EEXIST)
    throw std::runtime_error("conflict authority boot epoch has already served");
  if (markError != 0)
    throw std::system_error(markError, std::generic_category(), "reserve conflict authority boot");
}

ndn_service_framework::ServiceProvider::RequestHandler
makeConflictHandler(const NativeJson& config, const std::filesystem::path& base,
                    const std::string& identity)
{
  std::map<std::string, std::shared_ptr<EVP_PKEY>> providerKeys;
  for (const auto& entry : config.at("resources").items()) {
    if (entry.value().contains("provider_offer_public_key_file")) {
      providerKeys.emplace(entry.key(), loadKey(
        base / entry.value().at("provider_offer_public_key_file").get<std::string>(), false));
    }
  }
  const auto authority = std::make_shared<detail::ConflictPermitAuthority>(
    config, identity, loadKey(base / config.at("signing_key_file").get<std::string>(), true),
    std::move(providerKeys));
  reserveAuthorityBoot(config, base, identity);
  return [authority] (const ndn::Name& requester, const ndn::Name&, const ndn::Name&,
                      const ndn::Name&, const ndn_service_framework::RequestMessage& request) {
    ndn_service_framework::ResponseMessage response;
    try {
      const auto value = nativeParseJson(bufferText(request.getPayload()), 8);
      const auto result = authority->process(requester.toUri(), value, nowMs());
      auto payload = buffer(nativeCanonicalJson(result));
      response.setStatus(true);
      response.setPayload(payload, payload.size());
    }
    catch (const std::exception& error) {
      response.setStatus(false);
      response.setErrorInfo(std::string("DI_CONFLICT_AUTHORITY_REJECTED: ") + error.what());
    }
    return response;
  };
}

ndn_service_framework::ServiceProvider::RequestHandler
makeGrantHandler(const NativeJson& root, const NativeJson& authority,
                 const std::filesystem::path& base, const std::string& identity)
{
  NativeGrantIssuerConfig issuerConfig;
  issuerConfig.authorityIdentity = identity;
  issuerConfig.protectionEpoch = authority.at("protection_epoch").get<std::string>();
  issuerConfig.keyId = authority.at("content_key_id").get<std::string>();
  issuerConfig.authorityPrivateKey = loadKey(
    base / authority.at("authority_private_key_file").get<std::string>(), true);
  if (authority.contains("requester_public_key_files")) {
    if (authority.contains("requester_identity") ||
        authority.contains("requester_public_key_file"))
      throw std::invalid_argument("requester registry conflicts with legacy requester fields");
    const auto& requesters = authority.at("requester_public_key_files");
    if (!requesters.is_object() || requesters.empty() || requesters.size() > 4096)
      throw std::invalid_argument("invalid authority requester registry");
    for (const auto& requester : requesters.items())
      issuerConfig.requesterPublicKeys.emplace(
        requester.key(), loadKey(base / requester.value().get<std::string>(), false));
  }
  else {
    issuerConfig.requesterIdentity = authority.at("requester_identity").get<std::string>();
    issuerConfig.requesterPublicKey = loadKey(
      base / authority.at("requester_public_key_file").get<std::string>(), false);
  }
  for (const auto& manifest : authority.at("allowed_model_manifests"))
    issuerConfig.allowedModelManifests.insert(manifest.get<std::string>());
  for (const auto& recipient : authority.at("recipient_public_key_files").items())
    issuerConfig.recipientPublicKeys.emplace(
      recipient.key(), loadKey(base / recipient.value().get<std::string>(), false));
  if (authority.contains("publication_sources")) {
    for (const auto& entry : authority.at("publication_sources").items()) {
      const auto& source = entry.value();
      issuerConfig.publicationSources.emplace(entry.key(), NativeGrantPublicationSource{
        source.at("model_name").get<std::string>(),
        source.at("model_content_digest").get<std::string>(),
        source.at("canonical_source_digest").get<std::string>(),
        source.value("initializer_object_digest", std::string{}),
        source.at("artifact_profile_digest").get<std::string>(),
        source.value("tokenizer_digest", std::string{})});
    }
  }
  auto contentKey = std::shared_ptr<std::vector<std::uint8_t>>(
    new std::vector<std::uint8_t>, [](auto* bytes) {
      if (bytes != nullptr && !bytes->empty())
        OPENSSL_cleanse(bytes->data(), bytes->size());
      delete bytes;
    });
  const auto content = readText(base / authority.at("content_key_file").get<std::string>(), 256);
  contentKey->assign(content.begin(), content.end());
  if (contentKey->empty()) throw std::invalid_argument("authority content key is empty");
  issuerConfig.contentKey = [contentKey](const std::string&, const std::string&) {
    return *contentKey;
  };
  auto issuer = std::make_shared<const NativeArtifactGrantIssuer>(std::move(issuerConfig));

  const auto maxTtlMs = root.value("max_grant_ttl_ms", static_cast<std::uint64_t>(60000));
  if (maxTtlMs == 0 || maxTtlMs > ndnsf::di::nativeMaxGrantTtlMs())
    throw std::invalid_argument("invalid max_grant_ttl_ms");

  return [issuer, identity, maxTtlMs](const ndn::Name& requesterIdentity,
                               const ndn::Name&, const ndn::Name&, const ndn::Name& invocationId,
                               const ndn_service_framework::RequestMessage& request) {
    const auto handlerStarted = detail::nativePhaseStarted();
    ndn_service_framework::ResponseMessage response;
    try {
      auto phaseStarted = detail::nativePhaseStarted();
      const auto envelope = nativeGrantAuthorityRequestFromJson(bufferText(request.getPayload()));
      if (requesterIdentity != ndn::Name(envelope.request.requesterIdentity) ||
          !issuer->isRequesterAuthorized(envelope.request.requesterIdentity))
        throw std::runtime_error("requester identity mismatch");
      const auto now = nowMs();
      if (envelope.expiresAtMs <= now || envelope.expiresAtMs - now > maxTtlMs)
        throw std::runtime_error("grant expiry exceeds authority policy");
      detail::logNativeWorkPhase(invocationId, "authority_request_decode", phaseStarted);
      phaseStarted = detail::nativePhaseStarted();
      const auto grant = issuer->issue(envelope.request, now, envelope.expiresAtMs,
                                        envelope.publishedManifestJson);
      detail::logNativeWorkPhase(invocationId, "authority_grant_issue", phaseStarted);
      phaseStarted = detail::nativePhaseStarted();
      auto payload = buffer(nativeKeyGrantJson(grant));
      response.setStatus(true);
      response.setPayload(payload, payload.size());
      detail::logNativeWorkPhase(invocationId, "authority_response_encode", phaseStarted);
    }
    catch (const std::exception& error) {
      response.setStatus(false);
      response.setErrorInfo(std::string("DI_PROTECTED_GRANT_REJECTED: ") + error.what());
    }
    // This complete interval retains failure paths and diagnostic overhead.
    detail::logNativeWorkPhase(invocationId, "authority_handler", handlerStarted);
    return response;
  };
}

} // namespace

int
main(int argc, char** argv)
{
  if (argc == 2 && std::string(argv[1]) == "--help") {
    usage(argv[0]);
    return 0;
  }
  if (argc != 3 || std::string(argv[1]) != "--config") {
    usage(argv[0]);
    return 2;
  }

  try {
    const auto configPath = std::filesystem::absolute(argv[2]);
    const auto base = configPath.parent_path();
    const auto root = nativeParseJson(readText(configPath, 2 * 1024 * 1024));
    const auto schema = root.value("schema", std::string{});
    const bool conflictAdmission = schema == "ndnsf-di-conflict-authority-v1";
    if (!conflictAdmission && schema != "ndnsf-di-native-authority-v1")
      throw std::invalid_argument("unsupported native authority configuration");
    const auto readyMarker = conflictAdmission ? "NATIVE_CONFLICT_AUTHORITY_READY"
                                               : "NATIVE_GRANT_AUTHORITY_READY";
    const auto& authority = root.at("authority");
    const auto identity = authority.at("identity").get<std::string>();
    const auto service = authority.at("service").get<std::string>();
    const auto group = authority.at("group").get<std::string>();
    const auto controller = authority.at("controller_identity").get<std::string>();
    const auto trustSchema = (base / authority.at("trust_schema_file").get<std::string>()).string();

    auto handler = conflictAdmission
      ? makeConflictHandler(root.at("conflict_admission"), base, identity)
      : makeGrantHandler(root, authority, base, identity);
    const bool alsoConflictAdmission = !conflictAdmission && root.contains("conflict_admission");
    const ndn::Name conflictService(detail::NATIVE_CONFLICT_SERVICE_NAME);
    if (alsoConflictAdmission && ndn::Name(service) == conflictService)
      throw std::invalid_argument("artifact grant and conflict admission services must differ");

    ndn::Face face;
    ndn::security::KeyChain keyChain;
    const auto authorityCert = getOrCreateIdentity(keyChain, ndn::Name(identity));
    const auto controllerCert = loadControllerCertificate(ndn::Name(controller), keyChain);
    keyChain.setDefaultIdentity(keyChain.getPib().getIdentity(ndn::Name(identity)));
    ndn_service_framework::ServiceProvider provider(
      face, ndn::Name(group), authorityCert, controllerCert, trustSchema);
    const auto registerService = [&provider](const ndn::Name& name, const char* marker,
                               ndn_service_framework::ServiceProvider::RequestHandler callback) {
      return provider.addScopedService(name, [marker] (const ndn_service_framework::RequestMessage&) {
        ndn_service_framework::ServiceProvider::AckDecision decision;
        decision.status = true;
        decision.message = marker;
        return decision;
      }, std::move(callback), ndn_service_framework::ServiceProvider::ServiceInvocationMode::TargetedOnly);
    };
    auto registration = registerService(ndn::Name(service), readyMarker, std::move(handler));
    auto conflictRegistration = alsoConflictAdmission
      ? registerService(conflictService, "NATIVE_CONFLICT_AUTHORITY_READY",
                        makeConflictHandler(root.at("conflict_admission"), base, identity))
      : decltype(registration){};
    provider.fetchPermissionsFromController(ndn::Name(controller));
    std::cout << "NATIVE_GRANT_AUTHORITY_PERMISSION_FETCH_ISSUED controller="
              << controller << std::endl;
    provider.init();
    const auto permissionBootstrapMs = root.value("permission_bootstrap_ms",
                                                  static_cast<std::uint64_t>(60000));
    if (permissionBootstrapMs == 0 || permissionBootstrapMs > 3600000)
      throw std::invalid_argument("invalid permission_bootstrap_ms");
    const auto permissionDeadline = std::chrono::steady_clock::now() +
      std::chrono::milliseconds(permissionBootstrapMs);
    const auto hasPermissions = [&] {
      return provider.hasProviderPermissionForService(ndn::Name(service)) &&
        (!alsoConflictAdmission || provider.hasProviderPermissionForService(conflictService));
    };
    while (!interrupted && (!hasPermissions() || !provider.isRequestDecryptionReady()) &&
           std::chrono::steady_clock::now() < permissionDeadline)
      face.processEvents(ndn::time::milliseconds(20));
    if (!hasPermissions())
      throw std::runtime_error("authority ProviderPermission was not installed before deadline");
    if (!provider.isRequestDecryptionReady())
      throw std::runtime_error("authority NAC-ABE request decryption was not ready before deadline");
    std::signal(SIGINT, onSignal);
    std::signal(SIGTERM, onSignal);
    std::cout << "NATIVE_GRANT_AUTHORITY_PERMISSION_READY service=" << service << std::endl;
    std::cout << readyMarker << " identity=" << identity
              << " service=" << service << std::endl;
    if (alsoConflictAdmission)
      std::cout << "NATIVE_CONFLICT_AUTHORITY_READY identity=" << identity
                << " service=" << conflictService << std::endl;
    detail::emitDeploymentReadiness(identity,
      identity + "@" + std::to_string(ndn::random::generateWord64()));
    const auto runForMs = root.value("run_for_ms", static_cast<std::uint64_t>(0));
    const auto deadline = runForMs == 0 ? std::chrono::steady_clock::time_point::max() :
      std::chrono::steady_clock::now() + std::chrono::milliseconds(runForMs);
    while (!interrupted && std::chrono::steady_clock::now() < deadline)
      face.processEvents(ndn::time::milliseconds(20));
    registration.close();
    return 0;
  }
  catch (const std::exception& error) {
    std::cerr << "NATIVE_GRANT_AUTHORITY_FAILED: " << error.what() << std::endl;
    return 1;
  }
}
