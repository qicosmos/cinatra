#include <asio/post.hpp>
#include <chrono>
#include <future>
#include <thread>
#include <vector>

#include "cinatra/ylt/coro_io/coro_io.hpp"
#include "doctest/doctest.h"

namespace {
using namespace std::chrono_literals;
using clock_type = std::chrono::steady_clock;

struct observed_wait {
  clock_type::duration elapsed;
  bool on_executor;
};

async_simple::coro::Lazy<observed_wait> observe(
    std::chrono::milliseconds delay, coro_io::ExecutorWrapper<> *executor) {
  const auto start = clock_type::now();
  co_await coro_io::sleep_for(delay);
  co_return observed_wait{
      clock_type::now() - start,
      executor->get_asio_executor().running_in_this_thread()};
}
}  // namespace

TEST_CASE(
    "worker timers rearm and drain pending awaits on the owning executor") {
  coro_io::io_context_pool pool(1);
  auto *executor = pool.get_executor();
  const std::chrono::milliseconds delays[]{150ms, 5ms, 70ms};
  std::vector<int> order;
  std::vector<observed_wait> results;
  std::promise<void> submitted;

  // Submit all three waits in one handler so the timer callback cannot run
  // between starting the longest wait and inserting an earlier deadline.
  asio::post(executor->get_asio_executor(), [&] {
    for (int index = 0; index < 3; ++index) {
      observe(delays[index], executor)
          .via(executor)
          .start([&, index](async_simple::Try<observed_wait> result) {
            order.push_back(index);
            results.push_back(result.value());
          });
    }
    submitted.set_value();
  });
  std::jthread worker([&pool] {
    pool.run();
  });
  submitted.get_future().wait();
  pool.stop();
  worker.join();

  const std::vector<int> expected{1, 2, 0};
  REQUIRE(order == expected);
  REQUIRE(results.size() == expected.size());
  for (size_t i = 0; i < results.size(); ++i) {
    CHECK(results[i].on_executor);
    CHECK(results[i].elapsed >= delays[expected[i]]);
  }
}

TEST_CASE("worker timers allow scheduling from outside the worker") {
  coro_io::io_context_pool pool(1);
  auto *executor = pool.get_executor();
  auto task = [](coro_io::ExecutorWrapper<> *executor)
      -> async_simple::coro::Lazy<observed_wait> {
    const auto start = clock_type::now();
    co_await executor->after(1ms);
    co_return observed_wait{
        clock_type::now() - start,
        executor->get_asio_executor().running_in_this_thread()};
  };

  std::promise<observed_wait> completed;
  // Start without via() so await_suspend runs on the test thread.
  task(executor).start([&](async_simple::Try<observed_wait> result) {
    completed.set_value(result.value());
  });
  pool.stop();
  const auto result = completed.get_future().get();
  CHECK(result.elapsed >= 1ms);
  CHECK(result.on_executor);
}
