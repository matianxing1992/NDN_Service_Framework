// Optional LD_PRELOAD probe for installed native validation and crypto boundaries.
// It forwards every call unchanged; no packet, key or signature bytes are recorded.
#include <openssl/evp.h>
#include <ndn-cxx/security/validator.hpp>
#include <ndn-cxx/security/validation-policy-config.hpp>
#include <ndn-cxx/security/key-chain.hpp>

#include <dlfcn.h>
#include <fcntl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <functional>
#include <memory>

namespace {

thread_local bool inValidatorEntry = false;
thread_local bool inSigningEntry = false;

uint64_t
now(clockid_t clock)
{
  timespec value{};
  clock_gettime(clock, &value);
  return uint64_t(value.tv_sec) * 1000000000 + value.tv_nsec;
}

int
traceFile()
{
  static const int fd = [] {
    const char* directory = std::getenv("NDNSF_CRYPTO_TRACE_DIR");
    if (directory == nullptr) {
      return -1;
    }
    char path[4096];
    const int size = std::snprintf(path, sizeof(path), "%s/crypto-%d.csv", directory, getpid());
    if (size < 0 || size >= int(sizeof(path))) {
      std::abort();
    }
    const int result = open(path, O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    if (result < 0) {
      std::abort();
    }
    return result;
  }();
  return fd;
}

template<typename Function>
Function
next(const char* name)
{
  const auto symbol = dlsym(RTLD_NEXT, name);
  if (symbol == nullptr) {
    std::abort();
  }
  return reinterpret_cast<Function>(symbol);
}

void
append(int fd, const char* operation, uint64_t stamp, uint64_t wall, uint64_t cpu,
       int result, unsigned interval)
{
  char row[256];
  const int size = std::snprintf(row, sizeof(row), "%llu,%d,%ld,%s,%llu,%llu,%d,%u\n",
    static_cast<unsigned long long>(stamp), getpid(), syscall(SYS_gettid), operation,
    static_cast<unsigned long long>(wall), static_cast<unsigned long long>(cpu), result, interval);
  if (size <= 0 || size >= int(sizeof(row)) || write(fd, row, size) != size) std::abort();
}

unsigned
sampleInterval()
{
  static const unsigned interval = [] {
    const char* value = std::getenv("NDNSF_CRYPTO_TRACE_SAMPLE");
    if (value == nullptr) return 1U;
    char* end = nullptr;
    const auto parsed = std::strtoul(value, &end, 10);
    if (*value == '\0' || *end != '\0' || parsed == 0 || parsed > 65536) std::abort();
    return static_cast<unsigned>(parsed);
  }();
  return interval;
}

template<typename Function>
int
measure(const char* operation, Function&& call)
{
  const int fd = traceFile();
  if (fd < 0) {
    return call();
  }
  const auto interval = sampleInterval();
  static thread_local uint64_t calls = 0;
  const auto mixed = ++calls * uint64_t{11400714819323198485ULL};
  // Mix the index to avoid always selecting the same member of size/sign pairs.
  if (!inValidatorEntry && !inSigningEntry && (mixed ^ (mixed >> 32)) % interval != 0)
    return call();
  const auto wall = now(CLOCK_MONOTONIC);
  const auto cpu = now(CLOCK_THREAD_CPUTIME_ID);
  const int result = call();
  const auto cpuElapsed = now(CLOCK_THREAD_CPUTIME_ID) - cpu;
  const auto wallElapsed = now(CLOCK_MONOTONIC) - wall;
  append(fd, operation, wall, wallElapsed, cpuElapsed, result, interval);
  return result;
}

template<typename Function>
void
traceEntry(const char* operation, bool& active, bool force, Function&& call)
{
  if (traceFile() < 0) {
    call();
    return;
  }
  static thread_local uint64_t calls = 0;
  const auto mixed = ++calls * uint64_t{11400714819323198485ULL};
  if (!force && (mixed ^ (mixed >> 32)) % sampleInterval() != 0) {
    call();
    return;
  }
  const bool previous = active;
  active = true;
  try {
    measure(operation, [&] { call(); return 1; });
  }
  catch (...) {
    active = previous;
    throw;
  }
  active = previous;
}

} // namespace

namespace ndn::security {

void
Validator::validate(const Data& data, const DataValidationSuccessCallback& success,
                    const DataValidationFailureCallback& failure)
{
  static const auto function = next<void (*)(Validator*, const Data&,
    const DataValidationSuccessCallback&, const DataValidationFailureCallback&)>(
    "_ZN3ndn8security9Validator8validateERKNS_4DataERKSt8functionIFvS4_EERKS5_IFvS4_RKNS0_15ValidationErrorEEE");
  traceEntry("validator_entry", inValidatorEntry, inValidatorEntry,
             [&] { function(this, data, success, failure); });
}

void
KeyChain::sign(Data& data, const SigningInfo& parameters)
{
  static const auto function = next<void (*)(KeyChain*, Data&, const SigningInfo&)>(
    "_ZN3ndn8security8KeyChain4signERNS_4DataERKNS0_11SigningInfoE");
  traceEntry("keychain_sign", inSigningEntry, inSigningEntry || inValidatorEntry,
             [&] { function(this, data, parameters); });
}

void
Validator::requestCertificate(const std::shared_ptr<CertificateRequest>& request,
                               const std::shared_ptr<ValidationState>& state)
{
  static const auto function = next<void (*)(Validator*,
    const std::shared_ptr<CertificateRequest>&, const std::shared_ptr<ValidationState>&)>(
    "_ZN3ndn8security9Validator18requestCertificateERKSt10shared_ptrINS0_18CertificateRequestEE"
    "RKS2_INS0_15ValidationStateEE");
  if (!inValidatorEntry) {
    function(this, request, state);
    return;
  }
  measure("certificate_call", [&] { function(this, request, state); return 1; });
}

} // namespace ndn::security

namespace ndn::security::validator_config {

void
ValidationPolicyConfig::checkPolicy(const Data& data, const std::shared_ptr<ValidationState>& state,
                                    const ValidationContinuation& continuation)
{
  static const auto function = next<void (*)(ValidationPolicyConfig*, const Data&,
    const std::shared_ptr<ValidationState>&, const ValidationContinuation&)>(
    "_ZN3ndn8security16validator_config22ValidationPolicyConfig11checkPolicyERKNS_4DataE"
    "RKSt10shared_ptrINS0_15ValidationStateEERKSt8functionIFvRKS6_INS0_18CertificateRequestEESA_EE");
  if (!inValidatorEntry) {
    function(this, data, state, continuation);
    return;
  }
  measure("policy_call", [&] { function(this, data, state, continuation); return 1; });
}

} // namespace ndn::security::validator_config

extern "C" void observedSdkSign(const void*, ndn::Data&)
  asm("_ZNK3ndn3svs14KeyChainSigner4signERNS_4DataE");

extern "C" void
observedSdkSign(const void* owner, ndn::Data& data)
{
  static const auto function = next<void (*)(const void*, ndn::Data&)>(
    "_ZNK3ndn3svs14KeyChainSigner4signERNS_4DataE");
  traceEntry("sdk_sign", inSigningEntry, inSigningEntry || inValidatorEntry,
             [&] { function(owner, data); });
}

// Pin this diagnostic boundary to the measured SDK's exported GNU C++ symbol.
// Its nontrivial by-value arguments are preserved; no Worker layout is accessed.
using Task = std::function<void()>;
using Ticket = std::shared_ptr<const void>;
extern "C" bool observedWorkerPost(void*, Task, Ticket)
  asm("_ZN3ndn3svs6detail6Worker4postESt8functionIFvvEESt10shared_ptrIKvE");

extern "C" bool
observedWorkerPost(void* owner, Task task, Ticket ticket)
{
  static const auto function = next<bool (*)(void*, Task, Ticket)>(
    "_ZN3ndn3svs6detail6Worker4postESt8functionIFvvEESt10shared_ptrIKvE");
  const int fd = traceFile();
  if (fd < 0) return function(owner, std::move(task), std::move(ticket));
  const unsigned interval = sampleInterval();
  static thread_local uint64_t calls = 0;
  const auto mixed = ++calls * uint64_t{11400714819323198485ULL};
  if (!inValidatorEntry && (mixed ^ (mixed >> 32)) % interval != 0) {
    return function(owner, std::move(task), std::move(ticket));
  }
  const auto queued = now(CLOCK_MONOTONIC);
  const char* kind = inValidatorEntry ? "validation_return_queue" : "worker_queue";
  return function(owner, [fd, interval, queued, kind, task = std::move(task)] {
    const auto delay = now(CLOCK_MONOTONIC) - queued;
    try {
      task();
    }
    catch (...) {
      append(fd, kind, queued, delay, 0, 0, interval);
      throw;
    }
    append(fd, kind, queued, delay, 0, 1, interval);
  }, std::move(ticket));
}

extern "C" int
EVP_DigestVerifyFinal(EVP_MD_CTX* context, const unsigned char* signature, size_t size)
{
  static const auto function = next<decltype(&EVP_DigestVerifyFinal)>("EVP_DigestVerifyFinal");
  return measure("verify_final", [&] { return function(context, signature, size); });
}

extern "C" int
EVP_DigestSignFinal(EVP_MD_CTX* context, unsigned char* signature, size_t* size)
{
  static const auto function = next<decltype(&EVP_DigestSignFinal)>("EVP_DigestSignFinal");
  return measure(signature == nullptr ? "sign_size" : "sign_final",
                 [&] { return function(context, signature, size); });
}

extern "C" int
EVP_DigestVerifyInit(EVP_MD_CTX* context, EVP_PKEY_CTX** keyContext, const EVP_MD* digest,
                     ENGINE* engine, EVP_PKEY* key)
{
  static const auto function = next<decltype(&EVP_DigestVerifyInit)>("EVP_DigestVerifyInit");
  return measure("verify_init", [&] { return function(context, keyContext, digest, engine, key); });
}

extern "C" int
EVP_DigestSignInit(EVP_MD_CTX* context, EVP_PKEY_CTX** keyContext, const EVP_MD* digest,
                   ENGINE* engine, EVP_PKEY* key)
{
  static const auto function = next<decltype(&EVP_DigestSignInit)>("EVP_DigestSignInit");
  return measure("sign_init", [&] { return function(context, keyContext, digest, engine, key); });
}
