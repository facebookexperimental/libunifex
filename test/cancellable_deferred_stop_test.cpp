/*
 * Copyright (c) Facebook, Inc. and its affiliates.
 *
 * Licensed under the Apache License Version 2.0 with LLVM Exceptions
 * (the "License"); you may not use this file except in compliance with
 * the License. You may obtain a copy of the License at
 *
 *   https://llvm.org/LICENSE.txt
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

// A stop requested while the nested operation's start() is running is
// delivered by cancellable<>'s start() once the nested start() returns.
// cancellable<> must not let the operation be destroyed while that deferred
// stop() is still running, and a completion inside that stop() on the same
// thread must not wait for start().

#include <unifex/cancellable.hpp>
#include <unifex/inplace_stop_token.hpp>
#include <unifex/receiver_concepts.hpp>
#include <unifex/sender_concepts.hpp>
#include <unifex/spin_wait.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <exception>
#include <new>
#include <thread>
#include <type_traits>

namespace {

using namespace unifex;

constexpr unsigned char kPoison = 0xA5;

enum class stop_mode {
  // stop() lets another thread complete the operation, then writes to its
  // own state, as a stop() that loses a race with completion does.
  race_cross_thread_completion,
  // stop() completes the operation itself, on the starting thread.
  complete_inline,
};

struct shared_state {
  stop_mode mode = stop_mode::race_cross_thread_completion;
  std::atomic<void*> published{nullptr};
  void (*complete)(void*) noexcept = nullptr;
  void (*destroy)(shared_state&) noexcept = nullptr;
  unsigned char* storage = nullptr;
  std::size_t storage_size = 0;
  inplace_stop_source stop_source;
  std::atomic<bool> in_stop{false};
  std::atomic<bool> completer_entered{false};
  std::atomic<bool> destroyed{false};
  std::atomic<int> completions{0};
};

template <typename Receiver>
struct deferred_stop_op {
  template <typename R>
  deferred_stop_op(R&& receiver, shared_state* shared) noexcept
    : receiver_(std::forward<R>(receiver))
    , shared_(shared) {}

  void start() noexcept {
    shared_->complete = [](void* self) noexcept {
      static_cast<deferred_stop_op*>(self)->complete_with_value();
    };
    shared_->published.store(this, std::memory_order_release);
    // The stop arrives before start() returns, so cancellable<> defers it.
    shared_->stop_source.request_stop();
  }

  void complete_with_value() noexcept {
    if (try_complete(this)) {
      set_value(std::move(receiver_), 42);
    }
  }

  void stop() noexcept {
    shared_state* shared = shared_;
    if (shared->mode == stop_mode::complete_inline) {
      if (shared->published.exchange(nullptr, std::memory_order_acq_rel) &&
          try_complete(this)) {
        set_done(std::move(receiver_));
      }
      return;
    }
    shared->in_stop.store(true, std::memory_order_release);
    for (spin_wait spin;
         !shared->completer_entered.load(std::memory_order_acquire);) {
      spin.wait();
    }
    // Give the completion time to finish, unless it is held off.
    const auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(50);
    while (!shared->destroyed.load(std::memory_order_acquire) &&
           std::chrono::steady_clock::now() < deadline) {
      std::this_thread::yield();
    }
    ++stop_writes_;
  }

  Receiver receiver_;
  shared_state* shared_;
  int stop_writes_ = 0;
};

struct deferred_stop_sender {
  template <
      template <typename...> class Variant,
      template <typename...> class Tuple>
  using value_types = Variant<Tuple<int>>;

  template <template <typename...> class Variant>
  using error_types = Variant<std::exception_ptr>;

  static constexpr bool sends_done = true;

  template <typename Receiver>
  friend auto tag_invoke(
      tag_t<connect>,
      deferred_stop_sender&& self,
      Receiver&& receiver) noexcept {
    return deferred_stop_op<remove_cvref_t<Receiver>>{
        std::forward<Receiver>(receiver), self.shared_};
  }

  shared_state* shared_;
};

// Destroys the operation when it completes, then poisons its storage.
struct destroying_receiver {
  void set_value(int) && noexcept { finish(); }
  void set_error(std::exception_ptr) && noexcept { std::terminate(); }
  void set_done() && noexcept { finish(); }

  void finish() noexcept {
    shared_state* shared = shared_;  // *this is destroyed below
    shared->destroy(*shared);
    std::memset(shared->storage, kPoison, shared->storage_size);
    shared->destroyed.store(true, std::memory_order_release);
    shared->completions.fetch_add(1, std::memory_order_release);
  }

  friend inplace_stop_token
  tag_invoke(tag_t<get_stop_token>, const destroying_receiver& self) noexcept {
    return self.shared_->stop_source.get_token();
  }

  shared_state* shared_;
};

using op_t = decltype(connect(
    cancellable{deferred_stop_sender{nullptr}}, destroying_receiver{nullptr}));

struct op_storage {
  alignas(op_t) unsigned char bytes[sizeof(op_t)];

  bool poisoned() const {
    return std::all_of(std::begin(bytes), std::end(bytes), [](unsigned char b) {
      return b == kPoison;
    });
  }
};

op_t* start_op(op_storage& storage, shared_state& shared) {
  shared.storage = storage.bytes;
  shared.storage_size = sizeof(storage.bytes);
  shared.destroy = [](shared_state& s) noexcept {
    std::launder(reinterpret_cast<op_t*>(s.storage))->~op_t();
  };
  auto* op = ::new (static_cast<void*>(storage.bytes)) op_t(connect(
      cancellable{deferred_stop_sender{&shared}},
      destroying_receiver{&shared}));
  start(*op);
  return op;
}

TEST(cancellable_deferred_stop_test, cross_thread_completion_waits_for_stop) {
  for (int i = 0; i < 20; ++i) {
    op_storage storage;
    shared_state shared;
    std::thread completer([&shared] {
      for (spin_wait spin; !shared.in_stop.load(std::memory_order_acquire);) {
        spin.wait();
      }
      void* op = shared.published.exchange(nullptr, std::memory_order_acq_rel);
      shared.completer_entered.store(true, std::memory_order_release);
      shared.complete(op);
    });
    start_op(storage, shared);
    completer.join();
    EXPECT_EQ(1, shared.completions.load()) << "iteration " << i;
    EXPECT_TRUE(storage.poisoned())
        << "iteration " << i
        << ": stop() wrote to the operation after it was destroyed";
  }
}

TEST(cancellable_deferred_stop_test, inline_completion_in_stop_does_not_wait) {
  op_storage storage;
  shared_state shared;
  shared.mode = stop_mode::complete_inline;
  start_op(storage, shared);  // would hang if the completion waited
  EXPECT_EQ(1, shared.completions.load());
  EXPECT_TRUE(storage.poisoned())
      << "start() wrote to the operation after it was destroyed";
}

}  // namespace
