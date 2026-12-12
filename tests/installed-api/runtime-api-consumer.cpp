#include "NDNSF-DistributedInference/cpp/ndnsf-di/api.hpp"

#include <string>
#include <stdexcept>
#include <type_traits>
#include <utility>

int
main(int argc, char** argv)
{
  static_assert(sizeof(ndnsf::di::RuntimeConfig) > 0);
  static_assert(std::is_same_v<
    decltype(std::declval<const ndnsf::di::User&>().request(
      std::declval<ndnsf::di::wan::VideoRequest>())), ndnsf::di::RequestHandle>);
  ndnsf::di::RuntimeConfig config;
  if (argc != 2)
    return 3;
  config.nativeConfigPath = argv[1];
  try {
    auto runtime = ndnsf::di::Runtime::open(config);
    auto user = runtime->user();
    (void)user;
    return 0;
  }
  catch (const ndnsf::di::DiError& error) {
    (void)error;
    return 2;
  }
}
