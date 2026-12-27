#ifndef NDNSF_DISTRIBUTED_INFERENCE_TRAINING_SHARD_READER_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_TRAINING_SHARD_READER_HPP

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace ndnsf::di {

/** One local training sample. */
struct TrainingSample
{
  std::vector<float> features;
  std::vector<float> labels;
};

/** A padded, masked training batch ready for the fixed-shape graph. */
struct TrainingBatch
{
  /** Fixed graph row capacity. */
  std::size_t rows = 0;
  /** Number of rows carrying a real sample. */
  std::size_t validSamples = 0;
  std::size_t featureWidth = 0;
  std::size_t labelWidth = 0;
  /** Row-major [rows, featureWidth]. */
  std::vector<float> features;
  /** Row-major [rows, labelWidth]. */
  std::vector<float> labels;
  /** Row-major [rows, 1]; 1 for valid rows, 0 for padding. */
  std::vector<float> mask;
};

/** Read a bounded local shard in deterministic order. */
class TrainingShardReader
{
public:
  TrainingShardReader(std::vector<TrainingSample> samples, std::size_t featureWidth,
                      std::size_t labelWidth, std::size_t sampleCapacity = 0,
                      std::string version = {}, std::string digest = {});

  const std::string& version() const noexcept { return m_version; }
  const std::string& digest() const noexcept { return m_digest; }
  std::size_t sampleCount() const noexcept { return m_samples->size(); }
  std::size_t featureWidth() const noexcept { return m_featureWidth; }
  std::size_t labelWidth() const noexcept { return m_labelWidth; }
  std::size_t sampleCapacity() const noexcept { return m_sampleCapacity; }

  /** Read up to `count` rows starting at `begin`; the batch is padded to the
   * declared graph capacity with zero features/labels and a zero mask.  The
   * valid sample count is reported separately.  Non-empty expected
   * version/digest values bind the read to the admitted shard identity and
   * reject a stale or substituted shard before use. */
  TrainingBatch read(std::size_t begin, std::size_t count,
                     const std::string& expectedVersion = {},
                     const std::string& expectedDigest = {}) const;

private:
  // Each step owns a reader, but the validated rows are immutable across steps.
  std::shared_ptr<const std::vector<TrainingSample>> m_samples;
  std::size_t m_featureWidth = 0;
  std::size_t m_labelWidth = 0;
  std::size_t m_sampleCapacity = 0;
  std::string m_version;
  std::string m_digest;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_TRAINING_SHARD_READER_HPP
