#include "ndn-service-framework/detail/member-validation-handoff.hpp"

#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>

namespace {

using Handoff = ndn_service_framework::detail::MemberValidationHandoff;
using namespace std::chrono_literals;

void
require(bool condition)
{
  if (!condition)
    throw std::runtime_error("member validation handoff invariant failed");
}

} // namespace

int
main()
{
  Handoff handoff;
  const auto until = Handoff::Clock::now() + 10s;
  auto unused = [] { throw std::runtime_error("unexpected validation"); };
  require(!handoff.tryPost(unused));
  handoff.pollUntil(Handoff::Clock::now(), [] { return false; });
  require(!handoff.available());

  // Hold the reader in the first check, then fill the single pending slot.
  std::promise<void> started;
  std::promise<void> release;
  auto go = release.get_future();
  std::atomic<bool> stop{false};
  int checked = 0;
  std::thread reader([&] { handoff.pollUntil(until, [&] { return stop.load(); }); });
  const auto readerId = reader.get_id();
  while (!handoff.available() && Handoff::Clock::now() < until)
    std::this_thread::yield();
  require(handoff.tryPost([&] {
    require(std::this_thread::get_id() == readerId);
    ++checked;
    started.set_value();
    require(go.wait_until(until) == std::future_status::ready);
  }));
  require(started.get_future().wait_until(until) == std::future_status::ready);
  require(handoff.tryPost([&] {
    require(std::this_thread::get_id() == readerId);
    ++checked;
  }));
  require(!handoff.tryPost(unused));
  stop = true;
  release.set_value();
  reader.join();
  require(checked == 2 && !handoff.tryPost(unused));

  // Race the publisher against closing the poll. Count only accepted work.
  for (int round = 0; round < 100; ++round) {
    stop = false;
    int accepted = 0;
    checked = 0;
    std::thread worker([&] { handoff.pollUntil(until, [&] { return stop.load(); }); });
    while (!handoff.available() && Handoff::Clock::now() < until)
      std::this_thread::yield();
    require(handoff.available());
    for (int i = 0; i < 100; ++i) {
      if (i == 50)
        stop = true;
      if (handoff.tryPost([&] { ++checked; }))
        ++accepted;
    }
    worker.join();
    require(checked == accepted && !handoff.available());
  }
}
