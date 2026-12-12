#pragma once

#include <algorithm>
#include <asio/dispatch.hpp>
#include <asio/io_context.hpp>
#include <asio/steady_timer.hpp>
#include <chrono>
#include <functional>
#include <optional>
#include <utility>
#include <vector>

namespace coro_io::detail {

// Only constructed for an io_context_pool worker. The pool runs each context
// on one thread and drains its pending work before destroying the queue.
class worker_timer_queue {
  using clock = std::chrono::steady_clock;

  struct waiter {
    clock::time_point deadline;
    std::function<void()> resume;
  };

  static bool later(const waiter &left, const waiter &right) {
    return left.deadline > right.deadline;
  }

 public:
  explicit worker_timer_queue(asio::io_context::executor_type executor)
      : executor_(executor), timer_(executor) {}

  void add(clock::duration delay, std::function<void()> resume) {
    const auto now = clock::now();
    const auto wait = (std::max)(delay, clock::duration::zero());
    const auto max_deadline = (clock::time_point::max)();
    const auto latest_start = max_deadline - wait;
    const auto deadline = now <= latest_start ? now + wait : max_deadline;
    asio::dispatch(executor_,
                   [this, deadline, resume = std::move(resume)]() mutable {
                     waiters_.push_back({deadline, std::move(resume)});
                     std::push_heap(waiters_.begin(), waiters_.end(), later);
                     if (!firing_) {
                       arm();
                     }
                   });
  }

 private:
  void arm() {
    if (waiters_.empty()) {
      return;
    }

    const auto deadline = waiters_.front().deadline;
    if (armed_at_ && deadline >= *armed_at_) {
      return;
    }

    armed_at_ = deadline;
    timer_.expires_at(deadline);
    timer_.async_wait([this, deadline](const std::error_code &ec) {
      // An earlier deadline can replace this wait before its callback runs.
      if (ec == asio::error::operation_aborted || armed_at_ != deadline) {
        return;
      }

      armed_at_.reset();
      firing_ = true;
      const auto now = clock::now();
      while (!waiters_.empty() && waiters_.front().deadline <= now) {
        std::pop_heap(waiters_.begin(), waiters_.end(), later);
        auto resume = std::move(waiters_.back().resume);
        waiters_.pop_back();
        resume();
      }
      firing_ = false;
      arm();
    });
  }

  const asio::io_context::executor_type executor_;
  asio::steady_timer timer_;
  std::vector<waiter> waiters_;
  std::optional<clock::time_point> armed_at_;
  bool firing_ = false;
};

}  // namespace coro_io::detail
