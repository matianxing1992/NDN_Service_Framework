#include "ndn-service-framework/detail/member-signing.hpp"
#include "ndn-service-framework/detail/member-validation-handoff.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>

namespace {

using Handoff = ndn_service_framework::detail::MemberValidationHandoff;
using Signing = ndn_service_framework::detail::MemberSigning;
using namespace std::chrono_literals;

void
require(bool condition)
{
  if (!condition)
    throw std::runtime_error("member handoff invariant failed");
}

void
checkLatePost()
{
  boost::asio::io_context io;
  auto& signing = boost::asio::use_service<Signing>(io);
  std::size_t calls = 0;
  for (int i = 0; i < 2; ++i)
    signing.run(8, [&] (std::size_t) { ++calls; });
  require(calls == 16);
  require(io.poll() == 1);
  require(calls == 16);
  io.restart();
  try {
    signing.run(2, [] (std::size_t) { throw std::logic_error("publisher"); });
    require(false);
  }
  catch (const std::logic_error&) {
  }
  require(io.poll() == 1);
}

void
checkSigning(bool fail)
{
  boost::asio::io_context io;
  auto& signing = boost::asio::use_service<Signing>(io);
  std::array<int, 8> count{};
  std::promise<void> arrived;
  auto ready = arrived.get_future();
  const auto publisher = std::this_thread::get_id();
  std::size_t assisted = 0;
  std::future<void> worker;
  bool failed = false;
  try {
    signing.run(count.size(), [&] (std::size_t index) {
      if (std::this_thread::get_id() == publisher) {
        if (!worker.valid())
          worker = std::async(std::launch::async, [&] { require(io.poll_one() == 1); });
        require(ready.wait_for(5s) == std::future_status::ready);
      }
      else if (++assisted == 1) {
        arrived.set_value();
        if (fail)
          throw std::logic_error("helper");
      }
      ++count.at(index);
    });
  }
  catch (const std::logic_error&) {
    failed = true;
  }
  worker.get();
  require(failed == fail && assisted >= 1 && assisted <= 4);
  if (!fail) {
    for (int n : count)
      require(n == 1);
  }
}

} // namespace

int
main()
{
  checkLatePost();
  checkSigning(false);
  checkSigning(true);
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
