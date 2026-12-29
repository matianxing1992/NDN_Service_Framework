// Native pairing operations on an explicitly selected local KeyChain.
#include "ndn-service-framework/CertificateBootstrap.hpp"
#include "ndn-service-framework/device-pairing.hpp"

#include <ndn-cxx/util/io.hpp>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <fstream>
#include <iostream>
#include <map>
#include <stdexcept>

namespace {

namespace nsf = ndn_service_framework;

void
require(bool ok, const char* reason)
{
  if (!ok) {
    throw std::runtime_error(reason);
  }
}

// A credential is never printed or written over an existing file.
void
writeCredential(const char* path, const std::string& content)
{
  int fd = ::open(path, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
  require(fd >= 0, "cannot create private enrollment file");
  const auto written = ::write(fd, content.data(), content.size());
  if (::close(fd) != 0 || written != static_cast<ssize_t>(content.size())) {
    ::unlink(path);
    throw std::runtime_error("cannot write enrollment file");
  }
}

void
offer(ndn::KeyChain& keys, const ndn::Name& controller, const char* path, const char* output)
{
  struct stat info{};
  require(::lstat(path, &info) == 0 && S_ISREG(info.st_mode) &&
          info.st_uid == ::geteuid() && (info.st_mode & 0077) == 0, "unsafe pairing roster");
  std::ifstream file(path);
  std::map<ndn::Name, std::string> secrets, roles;
  std::string identity, secret, role;
  while (file >> identity) {
    const ndn::Name subject(identity);
    require((file >> secret >> role) && secrets.size() < 64 &&
            secrets.emplace(subject, secret).second,
            "invalid pairing roster");
    roles.emplace(subject, role);
  }
  require(file.eof(), "cannot read pairing roster");
  auto tokens = nsf::servePairingChallenges(keys, controller, secrets, [] {
    std::cout << "PAIR_READY" << std::endl;
  });
  std::string rows;
  for (const auto& [subject, token] : tokens) {
    rows += subject.toUri() + " " + token + " " + roles.at(subject) + "\n";
  }
  writeCredential(output, rows);
}

int
run(int argc, char** argv)
{
  require(argc >= 4, "usage: ndnsf-pair offer CONTROLLER ROSTER TOKENS | "
                     "discover DEVICE CONTROLLER TOKEN_FILE | enroll DEVICE CONTROLLER");
  const std::string op = argv[1];
  const ndn::Name subject(argv[2]);
  const char* pib = std::getenv("NDN_CLIENT_PIB");
  const char* tpm = std::getenv("NDN_CLIENT_TPM");
  require(pib && *pib && tpm && *tpm && !subject.empty(), "explicit local key store required");
  ndn::KeyChain keys(pib, tpm);
  require(keys.getPib().getPibLocator() == pib && keys.getPib().getTpmLocator() == tpm,
          "unexpected key store");

  if (op == "offer" && argc == 5) {
    offer(keys, subject, argv[3], argv[4]);
  }
  else if (op == "discover" && argc == 5) {
    const auto local = keys.getPib().getIdentity(subject).getDefaultKey().getDefaultCertificate();
    std::string secret;
    require(static_cast<bool>(std::getline(std::cin, secret)), "missing device credential");
    auto result = nsf::discoverPairingController(local, ndn::Name(argv[3]), secret);
    writeCredential(argv[4], result.enrollmentToken + "\n");
    ndn::io::save(result.controllerCertificate, std::cout);
  }
  else if (op == "enroll" && argc == 4) {
    const char* pin = std::getenv("NDNSF_CONTROLLER_CERT_FILE");
    require(pin && *pin, "set NDNSF_CONTROLLER_CERT_FILE to the authenticated Controller certificate");
    std::string token;
    std::getline(std::cin, token); // An empty input can only reuse an existing valid certificate.
    ndn::Face face;
    const auto cert = nsf::ensureControllerSignedCertificate(face, keys, ndn::Name(argv[3]),
                                                             subject, token);
    ndn::io::save(cert, std::cout);
  }
  else {
    throw std::invalid_argument("invalid pairing operation or argument count");
  }
  return 0;
}

} // namespace

int
main(int argc, char** argv)
{
  try {
    return run(argc, argv);
  }
  catch (const std::exception& error) {
    std::cerr << "pairing failed: " << error.what() << '\n';
    return 1;
  }
}
