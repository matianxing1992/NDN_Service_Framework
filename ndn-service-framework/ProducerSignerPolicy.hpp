#pragma once

#include <ndn-cxx/data.hpp>
#include <optional>
#include <string>

namespace ndn_service_framework {

/** Only the Producer's own signing identity can authenticate its namespace. */
class ProducerSignerPolicy
{
public:
  explicit ProducerSignerPolicy(const std::string& permissionFile = {});

  /** Call only after configured certificate/signature validation succeeds.
   * This checks namespace ownership; it does not verify packet signatures. */
  bool allowsValidatedSigner(const ndn::Data& data, const ndn::Name& producer) const;

  /** Resolve invocation ownership only at an authorized actor's exact boundary.
   * Call after cryptographic validation. Reserved words within actors are data. */
  std::optional<ndn::Name> findValidatedInvocationProducer(const ndn::Data& data) const;
};

} // namespace ndn_service_framework
