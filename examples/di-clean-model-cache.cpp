// Reclaim unused NDNSF-DI model source-cache entries.
//
// A live deployment declares its entry with a lease file under <cache-root>/leases
// (or --lease-dir). Cleanup skips leased entries, removes stale .pending-* staging
// directories, then removes entries older than --max-idle-hours or beyond the
// --max-bytes ceiling. Dry-run is the default; --apply performs the removals.
#include <openssl/evp.h>

#include <algorithm>
#include <unistd.h>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

std::string
sha256HexFile(const fs::path& path, std::uint64_t maxBytes)
{
  const auto size = fs::file_size(path);
  if (size > maxBytes) throw std::runtime_error("CLEAN_CACHE_OBJECT_TOO_LARGE");
  std::ifstream input(path, std::ios::binary);
  EVP_MD_CTX* context = EVP_MD_CTX_new();
  if (!context) throw std::runtime_error("CLEAN_CACHE_CRYPTO_UNAVAILABLE");
  bool ok = EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1;
  std::vector<char> buffer(1 << 20);
  while (ok && input) {
    input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    const auto got = input.gcount();
    if (got > 0) ok = EVP_DigestUpdate(context, buffer.data(), static_cast<std::size_t>(got)) == 1;
  }
  unsigned char out[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  ok = ok && EVP_DigestFinal_ex(context, out, &length) == 1 && length == 32;
  EVP_MD_CTX_free(context);
  if (!ok) throw std::runtime_error("CLEAN_CACHE_CRYPTO_FAILED");
  static const char* hex = "0123456789abcdef";
  std::string result(64, '0');
  for (unsigned int i = 0; i < length; ++i) {
    result[2 * i] = hex[out[i] >> 4];
    result[2 * i + 1] = hex[out[i] & 0xF];
  }
  return result;
}

std::string
sha256Hex(const std::string& value)
{
  unsigned char out[EVP_MAX_MD_SIZE];
  unsigned int length = 0;
  EVP_MD_CTX* context = EVP_MD_CTX_new();
  if (!context) throw std::runtime_error("CLEAN_CACHE_CRYPTO_UNAVAILABLE");
  const bool ok = EVP_DigestInit_ex(context, EVP_sha256(), nullptr) == 1 &&
                  EVP_DigestUpdate(context, value.data(), value.size()) == 1 &&
                  EVP_DigestFinal_ex(context, out, &length) == 1;
  EVP_MD_CTX_free(context);
  if (!ok || length != 32) throw std::runtime_error("CLEAN_CACHE_CRYPTO_FAILED");
  static const char* hex = "0123456789abcdef";
  std::string result(64, '0');
  for (unsigned int i = 0; i < length; ++i) {
    result[2 * i] = hex[out[i] >> 4];
    result[2 * i + 1] = hex[out[i] & 0xF];
  }
  return result;
}

struct Entry
{
  fs::path path;
  std::string id;
  std::uint64_t bytes = 0;
  std::int64_t idleSeconds = 0;
};

std::uint64_t
treeBytes(const fs::path& root)
{
  std::uint64_t total = 0;
  std::error_code error;
  for (fs::recursive_directory_iterator item(root, fs::directory_options::skip_permission_denied,
                                            error), end;
       item != end && !error; item.increment(error)) {
    std::error_code sizeError;
    if (item->is_regular_file(sizeError) && !sizeError)
      total += item->file_size(sizeError);
  }
  return total;
}

} // namespace

int
main(int argc, char** argv)
try {
  fs::path cacheRoot;
  fs::path leaseDir;
  std::uint64_t maxBytes = 0;
  double maxIdleHours = 0;
  bool apply = false;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];
    if (arg == "--cache-root" && i + 1 < argc) cacheRoot = fs::absolute(argv[++i]);
    else if (arg == "--lease-dir" && i + 1 < argc) leaseDir = fs::absolute(argv[++i]);
    else if (arg == "--max-bytes" && i + 1 < argc) maxBytes = std::stoull(argv[++i]);
    else if (arg == "--max-idle-hours" && i + 1 < argc) maxIdleHours = std::stod(argv[++i]);
    else if (arg == "--apply") apply = true;
    else throw std::invalid_argument("unknown or incomplete option: " + arg);
  }
  if (cacheRoot.empty()) throw std::invalid_argument(
    "usage: di-clean-model-cache --cache-root DIR [--lease-dir DIR] "
    "[--max-bytes N] [--max-idle-hours H] [--apply]");
  if (!fs::is_directory(cacheRoot) || fs::is_symlink(cacheRoot))
    throw std::runtime_error("CLEAN_CACHE_ROOT_INVALID");
  if (leaseDir.empty()) leaseDir = cacheRoot / "leases";

  const auto now = std::chrono::system_clock::now();
  std::vector<Entry> entries;
  std::uint64_t total = 0;
  for (const auto& item : fs::directory_iterator(cacheRoot)) {
    std::error_code error;
    if (!item.is_directory(error) || error) continue;
    const auto name = item.path().filename().string();
    if (name.rfind(".pending-", 0) == 0) {
      const auto marker = item.path() / "cache-identity.json";
      std::int64_t idle = 0;
      if (fs::exists(marker, error)) {
        const auto stamp = fs::last_write_time(marker, error);
        idle = std::chrono::duration_cast<std::chrono::seconds>(
          fs::file_time_type::clock::now() - stamp).count();
      }
      if (maxIdleHours > 0 && idle > static_cast<std::int64_t>(maxIdleHours * 3600)) {
        if (apply) fs::remove_all(item.path(), error);
        std::cout << "{\"action\":\"" << (apply ? "removed" : "would-remove")
                  << "\",\"staging\":\"" << item.path().string() << "\"}\n";
      }
      continue;
    }
    if (name.size() != 64 || !std::all_of(name.begin(), name.end(), [](char ch) {
          return std::isxdigit(static_cast<unsigned char>(ch)) != 0;
        })) {
      continue;
    }
    Entry entry;
    entry.path = item.path();
    entry.id = name;
    entry.bytes = treeBytes(entry.path);
    const auto stamp = fs::last_write_time(entry.path, error);
    entry.idleSeconds = std::chrono::duration_cast<std::chrono::seconds>(
      fs::file_time_type::clock::now() - stamp).count();
    total += entry.bytes;
    entries.push_back(std::move(entry));
  }
  // Oldest first: idle/over-capacity selection is by last use.
  std::sort(entries.begin(), entries.end(), [](const Entry& a, const Entry& b) {
    return a.idleSeconds > b.idleSeconds;
  });
  std::uint64_t remaining = total;
  std::uint64_t removed = 0;
  for (const auto& entry : entries) {
    const auto lease = leaseDir / (entry.id + ".lease");
    const bool leased = fs::is_regular_file(lease);
    const bool idle = maxIdleHours > 0 &&
      entry.idleSeconds > static_cast<std::int64_t>(maxIdleHours * 3600);
    const bool over = maxBytes > 0 && remaining > maxBytes;
    if (leased || (!idle && !over)) continue;
    if (apply) {
      const auto trash = cacheRoot / (".trash-" + std::to_string(::getpid()) + "-" + entry.id);
      std::error_code error;
      fs::rename(entry.path, trash, error);
      if (!error) fs::remove_all(trash, error);
      if (error) throw std::runtime_error("CLEAN_CACHE_REMOVE_FAILED: " + error.message());
    }
    remaining -= entry.bytes;
    removed += entry.bytes;
    std::cout << "{\"action\":\"" << (apply ? "removed" : "would-remove")
              << "\",\"entry\":\"" << entry.id << "\",\"bytes\":" << entry.bytes
              << ",\"idleSeconds\":" << entry.idleSeconds << ",\"leased\":false}\n";
  }
  std::cout << "{\"action\":\"summary\",\"entries\":" << entries.size()
            << ",\"bytesBefore\":" << total << ",\"bytesRemoved\":" << removed
            << ",\"bytesAfter\":" << remaining << ",\"applied\":" << (apply ? "true" : "false")
            << "}\n";
  return 0;
}
catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
