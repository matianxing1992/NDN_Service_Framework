/* -*- Mode: C++; c-file-style: "gnu"; indent-tabs-mode:nil -*- */
/*
 * Copyright (c) 2012-2021 University of California, Los Angeles
 *
 * This file is part of ndn-svs, synchronization library for distributed realtime
 * applications for NDN.
 *
 * ndn-svs library is free software: you can redistribute it and/or modify it under the
 * terms of the GNU Lesser General Public License as published by the Free Software
 * Foundation, in version 2.1 of the License.
 *
 * ndn-svs library is distributed in the hope that it will be useful, but WITHOUT ANY
 * WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS FOR A
 * PARTICULAR PURPOSE. See the GNU Lesser General Public License for more details.
 */


#include <ndn-cxx/face.hpp>
#include <ndn-cxx/security/key-chain.hpp>
#include <ndn-cxx/security/signing-helpers.hpp>
#include <ndn-cxx/security/transform/public-key.hpp>

#include "ndn-service-framework/common.hpp"
#include "tests/boost-test.hpp"
#include "ndn-service-framework/service-event-loop.hpp"

#include <boost/asio/steady_timer.hpp>
#include <ndn-cxx/util/dummy-client-face.hpp>

#include <cstdlib>
#include <optional>

namespace ndn_service_framework {
namespace test {

struct TestCoreFixture
{
  TestCoreFixture()
  {
  }

  ndn::Face m_face;

};

class ScopedEnvironmentVariable
{
public:
  ScopedEnvironmentVariable(const char* name, const char* value)
    : m_name(name)
  {
    if (const char* previous = std::getenv(name)) {
      m_previous = previous;
    }
    ::setenv(name, value, 1);
  }

  ~ScopedEnvironmentVariable()
  {
    if (m_previous) {
      ::setenv(m_name.c_str(), m_previous->c_str(), 1);
    }
    else {
      ::unsetenv(m_name.c_str());
    }
  }

private:
  std::string m_name;
  std::optional<std::string> m_previous;
};

BOOST_FIXTURE_TEST_SUITE(Core, TestCoreFixture)

BOOST_AUTO_TEST_CASE(ServiceEventsHandleTimersAndStopWithOutstandingWork)
{
  for (bool polling : {false, true}) {
    ndn::DummyClientFace face;
    auto& io = face.getIoContext();
    boost::asio::steady_timer outstanding(io, std::chrono::minutes(1));
    outstanding.async_wait([](const auto&) {});
    boost::asio::steady_timer timer(io, std::chrono::milliseconds(2));
    bool fired = false;
    timer.async_wait([&](const auto& error) {
      BOOST_CHECK(!error);
      fired = true;
      io.stop();
    });
    if (polling) {
      BOOST_CHECK(DEFAULT_POLL_FACE);
      processServiceEvents(face);
    }
    else {
      processServiceEvents(face, false);
    }
    BOOST_CHECK(fired);
    BOOST_CHECK(io.stopped());
  }
}

BOOST_AUTO_TEST_CASE(EcdsaPreferredSigningInfoFallsBackToRsa)
{
  ScopedEnvironmentVariable enableSplit("NDNSF_DISABLE_SPLIT_SIGNING", "0");
  ndn::KeyChain keyChain("pib-memory:ndnsf-signing-selection",
                         "tpm-memory:ndnsf-signing-selection");
  const ndn::Name dualIdentity("/test/ndnsf/signing/dual");
  const ndn::Name rsaOnlyIdentity("/test/ndnsf/signing/rsa-only");

  auto dual = keyChain.createIdentity(dualIdentity, ndn::RsaKeyParams(2048));
  auto dualRsa = dual.getDefaultKey().getDefaultCertificate();
  auto dualEc = keyChain.createKey(dual, ndn::EcKeyParams()).getDefaultCertificate();
  auto rsaOnly = keyChain.createIdentity(rsaOnlyIdentity, ndn::RsaKeyParams(2048))
                   .getDefaultKey()
                   .getDefaultCertificate();

  const auto selectedDual = getEcdsaSigningCertificateOrFallback(keyChain, dualRsa);
  BOOST_CHECK_EQUAL(selectedDual.getName(), dualEc.getName());
  BOOST_CHECK_EQUAL(getCertificateKeyType(selectedDual), ndn::KeyType::EC);
  const auto encryptionDualFromEc = getRsaEncryptionCertificateOrThrow(keyChain, dualEc);
  BOOST_CHECK_EQUAL(encryptionDualFromEc.getName(), dualRsa.getName());
  BOOST_CHECK_EQUAL(getCertificateKeyType(encryptionDualFromEc), ndn::KeyType::RSA);

  const auto selectedRsaOnly = getEcdsaSigningCertificateOrFallback(keyChain, rsaOnly);
  BOOST_CHECK_EQUAL(selectedRsaOnly.getName(), rsaOnly.getName());
  BOOST_CHECK_EQUAL(getCertificateKeyType(selectedRsaOnly), ndn::KeyType::RSA);

  ndn::Data signedDual("/test/ndnsf/signing/dual/data");
  signedDual.setContent("payload");
  keyChain.sign(signedDual, makeEcdsaPreferredSigningInfo(keyChain, dualIdentity));
  BOOST_CHECK_EQUAL(signedDual.getSignatureInfo().getKeyLocator().getName(),
                    dualEc.getName());

  ndn::Data signedRsaOnly("/test/ndnsf/signing/rsa-only/data");
  signedRsaOnly.setContent("payload");
  keyChain.sign(signedRsaOnly, makeEcdsaPreferredSigningInfo(keyChain, rsaOnlyIdentity));
  BOOST_CHECK_EQUAL(signedRsaOnly.getSignatureInfo().getKeyLocator().getName(),
                    rsaOnly.getName());

  {
    ScopedEnvironmentVariable disableSplit("NDNSF_DISABLE_SPLIT_SIGNING", "1");
    BOOST_CHECK_EQUAL(getEcdsaSigningCertificateOrFallback(keyChain, dualRsa).getName(),
                      dualRsa.getName());
  }
  keyChain.deleteCertificate(dual.getKey(dualEc.getKeyName()), dualEc.getName());
  BOOST_CHECK_EQUAL(getEcdsaSigningCertificateOrFallback(keyChain, dualRsa).getName(),
                    dualRsa.getName());
}

BOOST_AUTO_TEST_CASE(ConfiguredPiggybackOptionOptsIntoNewSvsMapping)
{
  ScopedEnvironmentVariable configuredApplicationParameters(
    "NDNSF_SVS_MAX_APP_PARAMS_BYTES", "5000");
  ndn::svs::SVSPubSubOptions options;
  BOOST_REQUIRE(!options.useMappingPiggyback);
  configureSvsPubSubOptionsFromEnvironment(options);
  BOOST_CHECK(options.useMappingPiggyback);
  BOOST_CHECK_EQUAL(options.maxApplicationParametersSize, 5000);
}

BOOST_AUTO_TEST_CASE(ConfiguredPeriodicSyncAppliesBeforeSvsConstruction)
{
  ScopedEnvironmentVariable configuredPeriodicSync(
    "NDNSF_SVS_PERIODIC_SYNC_MS", "1000");
  ndn::svs::SVSPubSubOptions options;

  configureSvsPubSubOptionsFromEnvironment(options);

  BOOST_REQUIRE(options.syncProtocol.periodicTimeout.has_value());
  BOOST_CHECK_EQUAL(*options.syncProtocol.periodicTimeout,
                    ndn::time::milliseconds(1000));
  BOOST_CHECK_EQUAL(options.syncProtocol.resolve().periodicTimeout,
                    ndn::time::milliseconds(1000));
}

// BOOST_AUTO_TEST_CASE(mergeStateVector)
// {
 
//   //BOOST_CHECK_EQUAL(missingData[0].high, 3);
// }

BOOST_AUTO_TEST_SUITE_END()

} 
} 
