#ifndef NDNSF_TESTS_FIXTURES_EXPERT_BACKEND_CHILD_HPP
#define NDNSF_TESTS_FIXTURES_EXPERT_BACKEND_CHILD_HPP

#include <string>
#include <vector>

namespace ndnsf::di::deepseek::tests {

/** Run the local Strata protocol fixture in a child of the current test executable. */
std::vector<std::string>
expertChildArguments();

/** Build the fixture environment without sharing an identity store across processes. */
std::vector<std::string>
expertChildEnvironment(const std::string& mode);

} // namespace ndnsf::di::deepseek::tests

#endif // NDNSF_TESTS_FIXTURES_EXPERT_BACKEND_CHILD_HPP
