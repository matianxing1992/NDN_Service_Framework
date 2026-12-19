#include "expert-parallel.hpp"

#include <algorithm>
#include <array>
#include <bitset>
#include <cmath>
#include <set>
#include <stdexcept>
#include <utility>

namespace ndnsf::di::deepseek {
namespace {

bool
allFinite(const std::vector<float>& values)
{
  return std::all_of(values.begin(), values.end(), [] (float x) { return std::isfinite(x); });
}

} // namespace

ExpertParallelPlan::ExpertParallelPlan(std::size_t layers, std::size_t experts,
                                       std::size_t topK, std::size_t width,
                                       std::vector<std::string> providers)
  : m_layers(layers)
  , m_experts(experts)
  , m_topK(topK)
  , m_width(width)
  , m_providers(std::move(providers))
{
  if (!layers || layers > (1U << 30) || !width || width > 16384 || experts > 256 ||
      !topK || topK > ExpertBatch::MAX_TOP_K || topK > experts ||
      m_providers.size() < 2 || m_providers.size() > experts)
    throw std::invalid_argument("DI_EP_GEOMETRY");
  std::set<std::string> unique;
  for (const auto& provider : m_providers) {
    if (provider.empty() || !unique.insert(provider).second)
      throw std::invalid_argument("DI_EP_PROVIDER");
  }
}

bool
ExpertParallelPlan::operator==(const ExpertParallelPlan& other) const
{
  return m_layers == other.m_layers && m_experts == other.m_experts &&
         m_topK == other.m_topK && m_width == other.m_width &&
         m_providers == other.m_providers;
}

std::size_t
ExpertParallelPlan::owner(std::size_t expert) const
{
  if (expert >= m_experts)
    throw std::invalid_argument("DI_EP_EXPERT");
  return expert % m_providers.size();
}

const std::string&
ExpertParallelPlan::provider(std::size_t rank) const
{
  return m_providers.at(rank);
}

void
ExpertParallelPlan::validate(const ExpertBatch& batch) const
{
  const bool prompt = batch.isPrompt();
  const auto rows = prompt ? batch.rowCount : 1;
  if (!batch.rowCount || batch.rowCount > ExpertBatch::MAX_ROWS ||
      batch.activations.size() != batch.rowCount * m_width || batch.expertIds.empty() ||
      batch.expertIds.size() > m_topK * rows || !allFinite(batch.activations))
    throw std::invalid_argument("DI_EP_ACTIVATION");
  const auto prefix = batch.expertIds.front() & ~0xffffLL;
  if (prefix < 0 || static_cast<std::size_t>((prefix & ~ExpertBatch::PROMPT) >> 32) >= m_layers ||
      (!prompt && (prefix & 0xffff0000LL) != 0) ||
      (prompt && static_cast<std::size_t>((prefix >> 16) & 65535) + rows > 65536))
    throw std::invalid_argument("DI_EP_LAYER_OR_POSITION");
  std::array<std::bitset<256>, ExpertBatch::MAX_ROWS> seen{};
  for (const auto id : batch.expertIds) {
    const auto row = static_cast<std::size_t>((id >> 8) & 255);
    const auto expert = static_cast<std::size_t>(id & 255);
    if ((id & ~0xffffLL) != prefix || row >= rows || expert >= m_experts ||
        seen[row].test(expert) || seen[row].count() == m_topK)
      throw std::invalid_argument("DI_EP_ROUTE");
    seen[row].set(expert);
  }
  for (std::size_t row = 0; row < rows; ++row) {
    if (seen[row].none())
      throw std::invalid_argument("DI_EP_UNUSED_ROW");
  }
}

std::size_t
ExpertParallelPlan::gatherRows(std::size_t rank, const std::vector<std::int64_t>& ids,
                               std::size_t rows) const
{
  if (degree() != 2 || rank >= degree() || !rows || rows > ExpertBatch::MAX_ROWS ||
      ids.size() != rows * m_topK)
    throw std::invalid_argument("DI_EP_GATHER_ROUTES");
  const auto prefix = ids.front() & ~0xffffLL;
  const bool prompt = (prefix & ExpertBatch::PROMPT) != 0;
  if (prefix < 0 || static_cast<std::size_t>((prefix & ~ExpertBatch::PROMPT) >> 32) >= m_layers ||
      (!prompt && (rows != 1 || (prefix & 0xffff0000LL))) ||
      static_cast<std::size_t>((prefix >> 16) & 65535) + rows > 65536)
    throw std::invalid_argument("DI_EP_GATHER_POSITION");
  std::size_t count = 0;
  for (std::size_t row = 0; row < rows; ++row) {
    std::bitset<256> seen;
    for (std::size_t slot = 0; slot < m_topK; ++slot) {
      const auto id = ids[row * m_topK + slot];
      const auto expert = id & 255;
      if ((id & ~255LL) != (prefix | static_cast<std::int64_t>(row << 8)) || seen.test(expert))
        throw std::invalid_argument("DI_EP_GATHER_SLOT");
      count += owner(expert) == rank;
      seen.set(expert);
    }
  }
  return count;
}

void
ExpertParallelPlan::validateAssignment(std::size_t rank, const ExpertBatch& batch) const
{
  validate(batch);
  for (const auto id : batch.expertIds) {
    if (owner(id & 255) != rank)
      throw std::invalid_argument("DI_EP_WRONG_OWNER");
  }
}

void
ExpertParallelPlan::validateReturn(const ExpertBatch& batch,
                                   const ExpertContributions& result) const
{
  if (result.expertIds != batch.expertIds || result.rowCount != batch.rowCount ||
      result.contributions.size() != batch.contributionRows() * m_width ||
      !allFinite(result.contributions))
    throw std::invalid_argument("DI_EP_RETURN");
}

ExpertContributions
ExpertParallelPlan::dispatch(const ExpertBatch& batch, const Dispatch& start,
                             const std::function<void()>& checkActive) const
{
  validate(batch);
  if (!start)
    throw std::invalid_argument("DI_EP_NO_EXCHANGE");
  const bool singlePeer = m_providers.size() == 2;
  std::vector<std::vector<std::size_t>> indices(singlePeer ? 0 : m_providers.size());
  for (std::size_t slot = 0; slot < batch.expertIds.size(); ++slot) {
    const auto rank = owner(batch.expertIds[slot] & 255);
    if (!rank)
      throw std::invalid_argument("DI_EP_LOCAL_SLOT");
    if (!singlePeer)
      indices[rank].push_back(slot);
  }
  if (singlePeer) {
    if (checkActive)
      checkActive();
    const auto receive = start(1, batch);
    if (checkActive)
      checkActive();
    auto result = receive(batch);
    validateReturn(batch, result);
    return result;
  }
  ExpertContributions combined;
  combined.rowCount = batch.rowCount;
  combined.expertIds = batch.expertIds;
  combined.contributions.resize(batch.contributionRows() * m_width);
  struct Pending
  {
    ExpertBatch batch;
    Receive receive;
  };
  std::vector<Pending> pending(indices.size());
  for (std::size_t rank = 1; rank < indices.size(); ++rank) {
    const auto& slots = indices[rank];
    if (slots.empty())
      continue;
    auto& part = pending[rank].batch;
    std::array<std::size_t, ExpertBatch::MAX_ROWS> rowMap{};
    if (!batch.isPrompt()) {
      part.rowCount = batch.rowCount;
      part.activations = batch.activations;
    }
    for (const auto slot : slots) {
      auto id = batch.expertIds[slot];
      if (batch.isPrompt()) {
        const auto row = (id >> 8) & 255;
        if (!rowMap[row]) {
          rowMap[row] = ++part.rowCount;
          const auto first = batch.activations.begin() + row * m_width;
          part.activations.insert(part.activations.end(), first, first + m_width);
        }
        id = (id & ~0xff00LL) | static_cast<std::int64_t>((rowMap[row] - 1) << 8);
      }
      part.expertIds.push_back(id);
    }
    if (checkActive)
      checkActive();
    pending[rank].receive = start(rank, part);
  }
  const auto stride = batch.isPrompt() ? m_width : batch.rowCount * m_width;
  for (std::size_t rank = 1; rank < pending.size(); ++rank) {
    const auto& slots = indices[rank];
    if (slots.empty())
      continue;
    const auto& [part, receive] = pending[rank];
    if (checkActive)
      checkActive();
    const auto result = receive(part);
    validateReturn(part, result);
    for (std::size_t i = 0; i < slots.size(); ++i) {
      std::copy_n(result.contributions.data() + i * stride, stride,
                  combined.contributions.data() + slots[i] * stride);
    }
  }
  return combined;
}

} // namespace ndnsf::di::deepseek
