#ifndef NDNSF_DISTRIBUTED_INFERENCE_ONNX_TENSOR_EXCHANGE_HPP
#define NDNSF_DISTRIBUTED_INFERENCE_ONNX_TENSOR_EXCHANGE_HPP

#include "NDNSF-DistributedInference/cpp/ndnsf-di/TensorBundleCodec.hpp"

#include <ndn-cxx/util/span.hpp>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace Ort {
struct SessionOptions;
} // namespace Ort

namespace ndnsf::di {

/**
 * Session-owned ONNX Runtime custom-op bridge for one in-graph tensor exchange.
 *
 * The owner registers the `ndnsf.di` domain on one SessionOptions via addTo().
 * It must stay alive until the Ort::Session has been created from those
 * options; each created kernel then retains the domain and op registration
 * until the session itself is destroyed.
 *
 * The custom ops copy no transport policy.  runWithExchange() binds one
 * synchronous exchange callback for the duration of a caller-supplied run().
 * Each graph node must carry a nonempty string attribute `step_id`; a node may
 * run at most once per run and only in the order declared by the caller.  The
 * callback receives a checked NamedTensorView borrowed from the ORT input and
 * an output span whose dtype, shape and byte count match the input.  Both the
 * view and the span are valid only for the duration of the callback.
 *
 * The implementation is CPU-only.  A CUDA session may place the node on the CPU
 * execution provider and use ORT's boundary copies until a CUDA-native kernel
 * exists.  No publishing, fetching, reduction, trust decision, deadline or
 * alternate transport occurs here.
 */
class OnnxTensorExchange
{
public:
  using Exchange = NativeTensorExchange;

  OnnxTensorExchange();
  ~OnnxTensorExchange();

  OnnxTensorExchange(const OnnxTensorExchange&) = delete;
  OnnxTensorExchange& operator=(const OnnxTensorExchange&) = delete;

  /** Register the session-owned custom-op domain on `options`. */
  void
  addTo(Ort::SessionOptions& options);

  /**
   * Run `run` with exactly one active exchange binding.
   *
   * `orderedStepIds` must be nonempty and unique.  Every declared step must be
   * observed exactly once, in order, and no undeclared step may run.  A second
   * concurrent call on the same instance, an empty callback, an empty run
   * callback, a callback exception, or an incomplete/misordered run is
   * rejected.  The binding is cleared on every outcome.  A failed exchange is
   * never retried within the same run.
   *
   * The exchange callback must be synchronous and must not retain the view or
   * the output span after it returns.  The implementation does not hold its
   * internal lock while invoking the callback, so an owner-supplied notifier or
   * cancellation path may wake a blocked callback.
   */
  void
  runWithExchange(const std::vector<std::string>& orderedStepIds,
                  Exchange exchange,
                  const std::function<void()>& run);

private:
  class Impl;
  std::unique_ptr<Impl> m_impl;
};

} // namespace ndnsf::di

#endif // NDNSF_DISTRIBUTED_INFERENCE_ONNX_TENSOR_EXCHANGE_HPP
