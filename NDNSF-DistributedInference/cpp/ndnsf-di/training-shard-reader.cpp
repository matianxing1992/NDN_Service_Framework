#include "NDNSF-DistributedInference/cpp/ndnsf-di/training-shard-reader.hpp"

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace ndnsf::di {

TrainingShardReader::TrainingShardReader(std::vector<TrainingSample> samples,
                                         std::size_t featureWidth,
                                         std::size_t labelWidth,
                                         std::size_t sampleCapacity,
                                         std::string version,
                                         std::string digest)
  : m_samples(std::make_shared<const std::vector<TrainingSample>>(std::move(samples)))
  , m_featureWidth(featureWidth)
  , m_labelWidth(labelWidth)
  , m_sampleCapacity(sampleCapacity)
  , m_version(std::move(version))
  , m_digest(std::move(digest))
{
  if (m_featureWidth == 0 || m_labelWidth == 0)
    throw std::invalid_argument("training shard feature and label widths must be positive");
  if (m_sampleCapacity == 0)
    throw std::invalid_argument("training shard graph capacity must be positive");
  if (m_samples->empty())
    throw std::invalid_argument("training shard has no samples");
  for (const auto& sample : *m_samples) {
    if (sample.features.size() != m_featureWidth || sample.labels.size() != m_labelWidth)
      throw std::invalid_argument("training shard sample dimensions do not match its declared width");
    for (const auto value : sample.features)
      if (!std::isfinite(value))
        throw std::invalid_argument("training shard features contain a non-finite value");
    for (const auto value : sample.labels)
      if (!std::isfinite(value))
        throw std::invalid_argument("training shard labels contain a non-finite value");
  }
}

TrainingBatch
TrainingShardReader::read(std::size_t begin, std::size_t count,
                          const std::string& expectedVersion,
                          const std::string& expectedDigest) const
{
  if (!expectedVersion.empty() && expectedVersion != m_version)
    throw std::invalid_argument("training shard version differs from the admitted version");
  if (!expectedDigest.empty() && expectedDigest != m_digest)
    throw std::invalid_argument("training shard digest differs from the admitted digest");
  if (count == 0)
    throw std::invalid_argument("training shard read count must be positive");
  if (count > m_sampleCapacity)
    throw std::invalid_argument("training shard read exceeds the fixed graph row capacity");
  if (begin >= sampleCount() || count > sampleCount() - begin)
    throw std::out_of_range("training shard read crosses the shard or begins after its last sample");
  const auto valid = count;

  TrainingBatch batch;
  batch.rows = m_sampleCapacity;
  batch.validSamples = valid;
  batch.featureWidth = m_featureWidth;
  batch.labelWidth = m_labelWidth;
  batch.features.assign(batch.rows * m_featureWidth, 0.0f);
  batch.labels.assign(batch.rows * m_labelWidth, 0.0f);
  batch.mask.assign(batch.rows, 0.0f);
  for (std::size_t row = 0; row < valid; ++row) {
    const auto& sample = m_samples->at(begin + row);
    std::copy(sample.features.begin(), sample.features.end(),
              batch.features.begin() + static_cast<std::ptrdiff_t>(row * m_featureWidth));
    std::copy(sample.labels.begin(), sample.labels.end(),
              batch.labels.begin() + static_cast<std::ptrdiff_t>(row * m_labelWidth));
    batch.mask[row] = 1.0f;
  }
  return batch;
}

} // namespace ndnsf::di
