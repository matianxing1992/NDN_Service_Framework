#ifndef NDNSF_DI_GGUF_CAPTURE_BLOCKS_HPP
#define NDNSF_DI_GGUF_CAPTURE_BLOCKS_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/NativeCanonicalJson.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace ndnsf::di {

/**
 * Sequential writer for one private, single-file GGUF tensor capture.
 *
 * Tensors are stored as canonical row chunks in an anonymous temporary file;
 * only publish() creates a visible destination. The row count is shape[0]. One
 * row spans shape[1..] as four-byte little-endian elements. Rows are filled in
 * blocks of at most min(32, 4 MiB / row) rows. A failed append poisons the
 * writer so a partial capture can never be published.
 */
class GgufBlockWriter
{
public:
  explicit
  GgufBlockWriter(std::uint64_t limit = 256ULL << 20);
  ~GgufBlockWriter();

  GgufBlockWriter(const GgufBlockWriter&) = delete;
  GgufBlockWriter& operator=(const GgufBlockWriter&) = delete;

  /**
   * Append one float32 or nonnegative int32 tensor. The callback fills one
   * canonical row block at a time and must write exactly bytes into dst.
   */
  void
  append(const std::string& name, const std::string& dtype,
         const std::vector<std::int64_t>& shape,
         const std::function<void(std::size_t first, std::size_t rows, void* dst,
                                  std::size_t bytes)>& fill);

  /** Checked byte-buffer wrapper around append(). */
  void
  appendBytes(const std::string& name, const std::string& dtype,
              const std::vector<std::int64_t>& shape, const void* data,
              std::size_t bytes);

  /**
   * Atomically publish the capture to destination and return its total byte
   * count. The encoded size is checked against the writer limit and remaining
   * before any destination is created.
   */
  std::uint64_t
  publish(const std::filesystem::path& destination, const NativeJson& document,
          std::uint64_t remaining) const;

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

/**
 * Reader for one complete GGUF tensor capture file.
 *
 * The constructor verifies the header digest, every tensor manifest, the
 * exact file length, and every chunk digest, including tensors never read.
 * readRows() revalidates the chunks it touches, so a changed file is rejected
 * on access.
 */
class GgufBlockReader
{
public:
  explicit
  GgufBlockReader(const std::filesystem::path& file);
  ~GgufBlockReader();

  GgufBlockReader(const GgufBlockReader&) = delete;
  GgufBlockReader& operator=(const GgufBlockReader&) = delete;

  const NativeJson&
  document() const;

  /** Object mapping tensor name to {dtype, shape} only. */
  const NativeJson&
  tensors() const;

  /**
   * Read at least one row and at most 4 MiB. The range may cross chunk boundaries;
   * every touched chunk is checked against its manifest digest.
   */
  std::vector<std::uint8_t>
  readRows(const std::string& name, std::size_t first, std::size_t rows) const;

  /** Entire capture file byte count. */
  std::uint64_t
  size() const;

private:
  struct Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di

#endif // NDNSF_DI_GGUF_CAPTURE_BLOCKS_HPP
