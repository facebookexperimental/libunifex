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

// cancellable<> must not touch its operation state after a completion on
// another thread may have destroyed it. Here one thread starts an operation
// and a second thread completes it right after it is published; the receiver
// destroys the operation on completion and poisons its storage, and the
// starting thread checks that nothing wrote to the storage afterwards.

#include <unifex/cancellable.hpp>
#include <unifex/inplace_stop_token.hpp>
#include <unifex/receiver_concepts.hpp>
#include <unifex/sender_concepts.hpp>
#include <unifex/spin_wait.hpp>

#include <gtest/gtest.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <new>
#include <random>
#include <thread>
#include <type_traits>
#include <vector>

namespace {

using namespace unifex;

constexpr unsigned char kPoison = 0xA5;

struct shared_state {
  std::atomic<void*> published{nullptr};
  void (*complete)(void*) noexcept = nullptr;
  void (*destroy)(shared_state&) noexcept = nullptr;
  unsigned char* storage = nullptr;
  std::size_t storage_size = 0;
  inplace_stop_source stop_source;  // a stoppable token selects stop_type
  std::atomic<long> completions{0};
};

template <typename Receiver>
struct handoff_op {
  template <typename R>
  handoff_op(R&& receiver, shared_state* shared) noexcept
    : receiver_(std::forward<R>(receiver))
    , shared_(shared) {}

  void start() noexcept {
    shared_->complete = [](void* self) noexcept {
      static_cast<handoff_op*>(self)->complete();
    };
    shared_->published.store(this, std::memory_order_release);
  }

  void complete() noexcept {
    if (try_complete(this)) {
      set_value(std::move(receiver_), 42);
    }
  }

  void stop() noexcept {
    if (shared_->published.exchange(nullptr, std::memory_order_acq_rel) !=
            nullptr &&
        try_complete(this)) {
      set_done(std::move(receiver_));
    }
  }

  Receiver receiver_;
  shared_state* shared_;
};

struct handoff_sender {
  template <
      template <typename...> class Variant,
      template <typename...> class Tuple>
  using value_types = Variant<Tuple<int>>;

  template <template <typename...> class Variant>
  using error_types = Variant<std::exception_ptr>;

  static constexpr bool sends_done = true;

  template <typename Receiver>
  friend auto tag_invoke(
      tag_t<connect>, handoff_sender&& self, Receiver&& receiver) noexcept {
    return handoff_op<remove_cvref_t<Receiver>>{
        std::forward<Receiver>(receiver), self.shared_};
  }

  shared_state* shared_;
};

// Destroys the operation when it completes, as a coroutine frame or a
// detached spawn would, then poisons its storage.
struct destroying_receiver {
  void set_value(int) && noexcept { finish(); }
  void set_error(std::exception_ptr) && noexcept { std::terminate(); }
  void set_done() && noexcept { finish(); }

  void finish() noexcept {
    shared_state* shared = shared_;  // *this is destroyed below
    shared->destroy(*shared);
    std::memset(shared->storage, kPoison, shared->storage_size);
    shared->completions.fetch_add(1, std::memory_order_release);
  }

  friend inplace_stop_token
  tag_invoke(tag_t<get_stop_token>, const destroying_receiver& self) noexcept {
    return self.shared_->stop_source.get_token();
  }

  shared_state* shared_;
};

using op_t = decltype(connect(
    cancellable{handoff_sender{nullptr}}, destroying_receiver{nullptr}));

bool poisoned(const unsigned char* storage, std::size_t size) {
  return std::all_of(
      storage, storage + size, [](unsigned char b) { return b == kPoison; });
}

// Each pair stops after this many iterations or this long, whichever is first,
// so a slow or oversubscribed machine shortens the run instead of timing out.
constexpr long kMaxIterations = 500000;
constexpr auto kTimeBudget = std::chrono::seconds(2);
// One iteration waiting this long means a completion never arrived.
constexpr auto kIterationWatchdog = std::chrono::seconds(30);

// Returns the number of iterations in which something wrote to the
// operation's storage after the operation was destroyed.
long run_pair(unsigned seed) {
  alignas(op_t) unsigned char storage[sizeof(op_t)];
  shared_state shared;
  shared.storage = storage;
  shared.storage_size = sizeof(op_t);
  shared.destroy = [](shared_state& s) noexcept {
    std::launder(reinterpret_cast<op_t*>(s.storage))->~op_t();
  };

  std::atomic<bool> done{false};
  std::thread completer([&] {
    std::minstd_rand rng(seed);
    // Poll hot so a completion can land right after publication, but yield
    // now and then so an oversubscribed machine still runs the starter.
    unsigned idle = 0;
    while (!done.load(std::memory_order_acquire)) {
      if (void* op =
              shared.published.exchange(nullptr, std::memory_order_acq_rel)) {
        // Vary where the completion lands relative to the starting thread.
        for (volatile unsigned spin = 0, n = rng() % 8; spin < n;) {
          spin = spin + 1;
        }
        shared.complete(op);
        idle = 0;
      } else if (++idle % 1024 == 0) {
        std::this_thread::yield();
      }
    }
  });

  long writes_after_destroy = 0;
  const auto deadline = std::chrono::steady_clock::now() + kTimeBudget;
  for (long i = 0; i < kMaxIterations &&
       (i % 1024 != 0 || std::chrono::steady_clock::now() < deadline);
       ++i) {
    const long before = shared.completions.load(std::memory_order_relaxed);
    auto* op = ::new (static_cast<void*>(storage)) op_t(connect(
        cancellable{handoff_sender{&shared}}, destroying_receiver{&shared}));
    start(*op);
    // The clock is read only every few thousand waits.
    std::chrono::steady_clock::time_point waiting_since{};
    spin_wait spin;
    for (unsigned n = 1;
         shared.completions.load(std::memory_order_acquire) == before;
         ++n) {
      spin.wait();
      if (n % 4096 != 0) {
        continue;
      }
      const auto now = std::chrono::steady_clock::now();
      if (n == 4096) {
        waiting_since = now;
      } else if (now - waiting_since > kIterationWatchdog) {
        // The operation may still be in use, so the test cannot go on.
        std::fprintf(
            stderr,
            "cancellable_lifetime_test: no completion after %lld s in "
            "iteration %ld\n",
            static_cast<long long>(kIterationWatchdog.count()),
            i);
        std::abort();
      }
    }
    if (!poisoned(storage, sizeof(storage))) {
      ++writes_after_destroy;
    }
  }
  done.store(true, std::memory_order_release);
  completer.join();
  return writes_after_destroy;
}

TEST(cancellable_lifetime_test, cross_thread_completion_right_after_start) {
  // Two busy threads per pair, so at most one pair per two hardware threads.
  const unsigned pairs =
      std::clamp(std::thread::hardware_concurrency() / 2, 1u, 16u);
  std::vector<std::thread> threads;
  std::vector<long> writes(pairs, 0);
  for (unsigned p = 0; p < pairs; ++p) {
    threads.emplace_back([&writes, p] { writes[p] = run_pair(1000 + p); });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  long total = 0;
  for (long w : writes) {
    total += w;
  }
  EXPECT_EQ(0, total) << "cancellable<> wrote to a destroyed operation";
}

}  // namespace
