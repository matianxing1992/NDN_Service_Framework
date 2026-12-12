#ifndef NDNSF_DISTRIBUTED_REPO_EXAMPLES_REPO_TEST_DIRECTORY_HPP
#define NDNSF_DISTRIBUTED_REPO_EXAMPLES_REPO_TEST_DIRECTORY_HPP

#include "tests/fixtures/test-resource-paths.hpp"

#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>

namespace ndnsf_distributed_repo {

/** Own the stores and SQLite side files created by a local Repo test. */
class RepoTestDirectory
{
public:
  RepoTestDirectory()
  {
    auto pattern = ndnsf::test::makeTestScratchTemplate("ndnsf-repo");
    if (!::mkdtemp(pattern.data()))
      throw std::runtime_error("cannot create Repo test directory");
    m_path = pattern;
  }

  ~RepoTestDirectory()
  {
    std::error_code error;
    std::filesystem::remove_all(m_path, error);
  }

  RepoTestDirectory(const RepoTestDirectory&) = delete;
  RepoTestDirectory& operator=(const RepoTestDirectory&) = delete;

  const std::filesystem::path& path() const { return m_path; }

private:
  std::filesystem::path m_path;
};

} // namespace ndnsf_distributed_repo

#endif
