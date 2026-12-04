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

#include <unifex/coroutine.hpp>

#if !UNIFEX_NO_COROUTINES && __cplusplus >= 201911L

#  include <unifex/async_scope.hpp>
#  include <unifex/create_basic_sender.hpp>
#  include <unifex/inplace_stop_token.hpp>
#  include <unifex/let_value_with_stop_source.hpp>
#  include <unifex/single_thread_context.hpp>
#  include <unifex/stop_when.hpp>
#  include <unifex/sync_wait.hpp>
#  include <unifex/timed_single_thread_context.hpp>

#  include <atomic>
#  include <functional>
#  include <memory>
#  include <mutex>
#  include <optional>
#  include <thread>

#  include <gtest/gtest.h>

using namespace unifex;
using namespace std::chrono_literals;
using namespace testing;

namespace {

#  if defined(__clang_major__) && __clang_major__ < 18
// https://github.com/llvm/llvm-project/issues/58434
using S = _make_traits::sender_traits_literal;
#  else
#    define S
#  endif

struct timer_callback_base {
  virtual ~timer_callback_base() noexcept {}
};

template <typename Fn>
struct timer_callback_holder : public timer_callback_base {
  explicit timer_callback_holder(Fn&& fn) noexcept
    : fn_(std::forward<Fn>(fn)) {}

  void operator()() noexcept(noexcept(fn_())) { fn_(); }

  Fn fn_;
};

using timer_callback = std::shared_ptr<timer_callback_base>;

struct Copyable {
  explicit Copyable(size_t& count) noexcept : count_(count) {}

  Copyable(const Copyable& rhs) noexcept : count_(rhs.count_) { ++count_; }

  Copyable& operator=(const Copyable& rhs) noexcept {
    std::construct_at(this, rhs);
    return *this;
  }

  size_t& count_;
};

struct Moveable {
  explicit Moveable(size_t& count) noexcept : count_(count) {}

  Moveable(Moveable&& rhs) noexcept : count_(rhs.count_) { ++count_; }

  Moveable& operator=(Moveable&& rhs) noexcept {
    std::construct_at(this, std::forward<Moveable>(rhs));
    return *this;
  }

  size_t& count_;
};

#  if !UNIFEX_NO_EXCEPTIONS
struct ThrowOnCopy {
  explicit ThrowOnCopy() noexcept {}

  ThrowOnCopy(const ThrowOnCopy& /* rhs */) {
    throw std::runtime_error("cannot copy");
  }

  ThrowOnCopy& operator=(const ThrowOnCopy& rhs) {
    std::construct_at(this, rhs);
    return *this;
  }
};
#  endif
}  // namespace

struct create_basic_sender_test : public ::testing::Test {
  static constexpr auto kMsvcCopyPenalty{
#  if defined(_MSC_VER)
      1  // MSVC appears to introduce a spurious copy/move; possibly due to
         // failed copy elision
#  else
      0
#  endif
  };
  ~create_basic_sender_test() { sync_wait(scope.complete()); }

  template <typename Delay, typename Fn>
  void call_after(Delay delay, Fn&& fn) {
    scope.detached_spawn(
        schedule_after(timer.get_scheduler(), delay) |
        then(std::forward<Fn>(fn)));
  }

  template <typename Delay, typename Fn>
  timer_callback safe_call_after(Delay delay, Fn&& fn) {
    auto result{
        std::make_shared<timer_callback_holder<Fn>>(std::forward<Fn>(fn))};
    call_after(delay, [cb{std::weak_ptr{result}}]() noexcept(noexcept(fn())) {
      if (auto callback{cb.lock()}) {
        (*callback)();
      }
    });
    return result;
  }

  async_scope scope;
  single_thread_context context;
  timed_single_thread_context timer;
};
TEST_F(create_basic_sender_test, set_value_sync) {
  EXPECT_EQ(1234, sync_wait(create_basic_sender<int>([](auto event, auto& op) {
              if constexpr (event.is_start) {
                op.set_value(1234);
              }
            })));
}

#  if !UNIFEX_NO_EXCEPTIONS
TEST_F(create_basic_sender_test, set_error_sync) {
  EXPECT_THROW(
      sync_wait(create_basic_sender<int>([](auto event, auto& op) {
        if constexpr (event.is_start) {
          op.set_error(std::make_exception_ptr(std::runtime_error("fail")));
        }
      })),
      std::runtime_error);
}
#  endif

TEST_F(create_basic_sender_test, set_value) {
  EXPECT_EQ(
      1234, sync_wait(create_basic_sender<int>([this](auto event, auto& op) {
        if constexpr (event.is_start) {
          call_after(100ms, safe_callback<>(op));
        } else if constexpr (event.is_callback) {
          op.set_value(1234);
        }
      })));
}

TEST_F(create_basic_sender_test, non_cancellable_set_value) {
  EXPECT_EQ(
      1234,
      sync_wait(stop_when(
          create_basic_sender<int>(
              [this](auto event, auto& op) {
                if constexpr (event.is_start) {
                  call_after(500ms, safe_callback<>(op));
                } else if constexpr (event.is_callback) {
                  op.set_value(1234);
                }
              },
              with_sender_traits<S{.sends_done = false}>),
          schedule_after(timer.get_scheduler(), 100ms))));
}

#  if !UNIFEX_NO_EXCEPTIONS
TEST_F(create_basic_sender_test, set_error) {
  EXPECT_THROW(
      sync_wait(create_basic_sender<int>([this](auto event, auto& op) {
        if constexpr (event.is_start) {
          call_after(100ms, safe_errback<>(op));
        } else if constexpr (event.is_errback) {
          op.set_error(std::make_exception_ptr(std::runtime_error("fail")));
        }
      })),
      std::runtime_error);
}

TEST_F(create_basic_sender_test, non_cancellable_set_error) {
  EXPECT_THROW(
      sync_wait(stop_when(
          create_basic_sender<int>(
              [this](auto event, auto& op) {
                if constexpr (event.is_start) {
                  call_after(500ms, safe_errback<>(op));
                } else if constexpr (event.is_errback) {
                  op.set_error(
                      std::make_exception_ptr(std::runtime_error("fail")));
                }
              },
              with_sender_traits<S{.sends_done = false}>),
          schedule_after(timer.get_scheduler(), 100ms))),
      std::runtime_error);
}
#  endif

TEST_F(create_basic_sender_test, set_done) {
  bool stopped{false};
  EXPECT_FALSE(sync_wait(stop_when(
      on(context.get_scheduler(),
         create_basic_sender<int>([this, &stopped](auto event, auto& op) {
           if constexpr (event.is_start) {
             call_after(500ms, safe_callback<>(op));
           } else if constexpr (event.is_callback) {
             op.set_value(1234);
           } else if constexpr (event.is_stop) {
             stopped = true;
             op.set_done();
           }
         })),
      schedule_after(timer.get_scheduler(), 100ms))));

  EXPECT_TRUE(stopped);
}

TEST_F(create_basic_sender_test, set_done_with_unsafe_cb_and_context) {
  EXPECT_FALSE(sync_wait(stop_when(
      on(context.get_scheduler(),
         create_basic_sender<int>(
             [this](auto event, auto& op) mutable {
               if constexpr (event.is_start) {
                 auto [arg, callback] = unsafe_callback<>(op).opaque();
                 op.context() = safe_call_after(
                     500ms,
                     // Clang 15 cannot capture aliases
                     [arg{arg}, cb{callback}]() noexcept { (*cb)(arg); });
               } else if constexpr (event.is_callback) {
                 op.set_value(1234);
               } else if constexpr (event.is_stop) {
                 op.set_done();
               }
             },
             []() noexcept { return timer_callback{}; })),
      schedule_after(timer.get_scheduler(), 100ms))));
}

TEST_F(create_basic_sender_test, context_factory_with_receiver) {
  EXPECT_EQ(
      1234,
      sync_wait(
          on(context.get_scheduler(),
             create_basic_sender<int>(
                 [this](auto event, auto& op) {
                   EXPECT_TRUE(op.context());
                   if constexpr (event.is_start) {
                     call_after(100ms, safe_callback<>(op));
                   } else if constexpr (event.is_callback) {
                     op.set_value(1234);
                   }
                 },
                 [this](auto& receiver) noexcept {
                   return context.get_scheduler() == get_scheduler(receiver);
                 }))));
}

TEST_F(create_basic_sender_test, lock_factory) {
  EXPECT_EQ(
      1234,
      sync_wait(
          create_basic_sender<int>(
              [this](auto event, auto& op) {
                if constexpr (event.is_start) {
                  call_after(100ms, safe_callback<>(op));
                } else if constexpr (event.is_callback) {
                  op.set_value(1234);
                }
              },
              []() noexcept { return std::mutex{}; },
              [](std::mutex& mutex) noexcept {
                return std::lock_guard{mutex};
              })));
}

TEST_F(create_basic_sender_test, lock_factory_global) {
  std::mutex mutex;
  EXPECT_EQ(
      1234,
      sync_wait(
          create_basic_sender<int>(
              [this](auto event, auto& op) {
                if constexpr (event.is_start) {
                  call_after(100ms, safe_callback<>(op));
                } else if constexpr (event.is_callback) {
                  op.set_value(1234);
                }
              },
              []() noexcept { return std::tuple{}; },
              [&mutex]() noexcept { return std::lock_guard{mutex}; })));
}

TEST_F(create_basic_sender_test, early_cancellation) {
  bool started{false}, stopped{false};
  EXPECT_FALSE(sync_wait(let_value_with_stop_source(
      [&started, &stopped](auto& stop_source) mutable noexcept {
        stop_source.request_stop();
        return create_basic_sender<int>(
            [&started, &stopped](auto event, auto& /* op */) {
              if constexpr (event.is_start) {
                started = true;
              } else if constexpr (event.is_stop) {
                // Should not execute
                stopped = true;
              }
            });
      })));

  EXPECT_FALSE(started);
  EXPECT_FALSE(stopped);  // cancelled before start, stopped event not needed
}

TEST_F(create_basic_sender_test, late_callback) {
  bool stopped{false}, had_callback{false};
  EXPECT_FALSE(sync_wait(stop_when(
      on(context.get_scheduler(),
         create_basic_sender<int>([this, &stopped, &had_callback](
                                      auto event, auto& op) {
           if constexpr (event.is_start) {
             call_after(500ms, safe_callback<>(op, [&had_callback]() noexcept {
                          had_callback = true;
                        }));
           } else if constexpr (event.is_callback) {
             op.set_value(1234);
           } else if constexpr (event.is_stop) {
             stopped = true;
             op.set_done();
           }
         })),
      schedule_after(timer.get_scheduler(), 100ms))));

  EXPECT_TRUE(stopped);

  sync_wait(schedule_after(timer.get_scheduler(), 500ms));

  EXPECT_TRUE(had_callback);
}

#  if 0
TEST_F(create_basic_sender_test, callback_and_late_errback_with_args) {
  size_t copied{0}, moved{0}, late_errback{false};
    EXPECT_EQ(
        1234,
  sync_wait(
      create_basic_sender<int>([this, &copied, &moved, &late_errback](
                                   auto event, auto& op, auto&&... args) {
        if constexpr (event.is_start) {
          auto callback = safe_callback<int, const Copyable&, Moveable&&>(op);
          call_after(
              100ms,
              [&copied, &moved, callback{std::move(callback)}]() noexcept {
                callback(1234, Copyable{copied}, Moveable{moved});
              });

              auto errback =
                  safe_errback<int>(op, [&late_errback](int code) noexcept {
                    EXPECT_EQ(5678, code);
                    late_errback = true;
                  });
              call_after(500ms, [errback{std::move(errback)}]() noexcept {
                errback(5678);
              });
        } else if constexpr (event.is_callback) {
          auto [result, cp, mv] = std::tuple<decltype(args)...>{
              std::forward<decltype(args)>(args)...};
          op.set_value(result);
          (void)cp;
          (void)mv;
        } else if constexpr (event.is_errback) {
              auto [code] = std::tuple<decltype(args)...>{
                  std::forward<decltype(args)>(args)...};
              (void)code;
              FAIL();
            }
      })));

  EXPECT_EQ(0, copied);
  EXPECT_EQ(0, moved);

  sync_wait(schedule_after(timer.get_scheduler(), 500ms));

  EXPECT_TRUE(late_errback);
}
#  endif

namespace {

struct Body {
  create_basic_sender_test& test;
  size_t& copied;
  size_t& moved;
  bool& late_errback;

  void start(auto& op) {
    auto callback = safe_callback<int, const Copyable&, Moveable&&>(op);
    test.call_after(100ms, [this, callback{std::move(callback)}]() noexcept {
      callback(1234, Copyable{copied}, Moveable{moved});
    });

    bool& late{late_errback};
    auto errback = safe_errback<int>(op, [&late](int code) noexcept {
      EXPECT_EQ(5678, code);
      late = true;
    });
    test.call_after(
        500ms, [errback{std::move(errback)}]() noexcept { errback(5678); });
  }

  void callback(
      auto& op, int result, const Copyable& /* cp */, Moveable&& /* mv */) {
    op.set_value(result);
  }

  void errback(auto& /* op */, int /* code */) { FAIL(); }
};

}  // namespace

TEST_F(create_basic_sender_test, callback_and_late_errback_methods_with_args) {
  size_t copied{0}, moved{0};
  bool late_errback{false};

  EXPECT_EQ(
      1234,
      sync_wait(
          create_basic_sender<int>(Body{*this, copied, moved, late_errback})));

  EXPECT_EQ(0, copied);
  EXPECT_EQ(0, moved);

  sync_wait(schedule_after(timer.get_scheduler(), 500ms));

  EXPECT_TRUE(late_errback);
}

TEST_F(create_basic_sender_test, opaque_callback_no_fallback) {
  std::optional<basic_sender_opaque_callback<int>> safe;

  EXPECT_FALSE(sync_wait(stop_when(
      create_basic_sender<int>([this,
                                &safe](auto event, auto& op, auto&&... args) {
        if constexpr (event.is_start) {
          safe.emplace(safe_callback<int>(op).opaque());
          call_after(
              500ms, [ctx{safe->context()}, cb{safe->callback()}]() noexcept {
                (*cb)(ctx, 1234);
              });
        } else if constexpr (event.is_callback) {
          auto [result] = std::tuple{args...};
          op.set_value(result);
        } else if constexpr (event.is_stop) {
          op.set_done();
        }
      }),
      schedule_after(timer.get_scheduler(), 100ms))));

  sync_wait(schedule_after(timer.get_scheduler(), 500ms));
}

TEST_F(create_basic_sender_test, opaque_callback_exact_type_fallback) {
  int late_result{0};
  auto fallback{[&late_result](int result) { late_result = result; }};
  std::optional<
      basic_sender_opaque_callback_with_fallback<decltype(fallback), int>>
      safe;

  EXPECT_FALSE(sync_wait(stop_when(
      create_basic_sender<int>([this, &safe, &fallback](
                                   auto event, auto& op, auto&&... args) {
        if constexpr (event.is_start) {
          safe.emplace(safe_callback<int>(op, fallback).opaque());
          call_after(
              500ms, [ctx{safe->context()}, cb{safe->callback()}]() noexcept {
                (*cb)(ctx, 1234);
              });
        } else if constexpr (event.is_callback) {
          auto [result] = std::tuple{args...};
          op.set_value(result);
        } else if constexpr (event.is_stop) {
          op.set_done();
        }
      }),
      schedule_after(timer.get_scheduler(), 100ms))));

  sync_wait(schedule_after(timer.get_scheduler(), 500ms));
  EXPECT_EQ(1234, late_result);
}

TEST_F(create_basic_sender_test, opaque_callback_type_erased_fallback) {
  int late_result{0};
  using safe_callback_t =
      basic_sender_opaque_callback_with_fallback<std::function<void(int)>, int>;

  std::optional<safe_callback_t> safe;

  EXPECT_FALSE(sync_wait(stop_when(
      create_basic_sender<int>([this, &safe, &late_result](
                                   auto event, auto& op, auto&&... args) {
        if constexpr (event.is_start) {
          safe.emplace(safe_callback<int>(op, [&late_result](int result) {
                         late_result = result;
                       }).template opaque<safe_callback_t>());
          call_after(
              500ms, [ctx{safe->context()}, cb{safe->callback()}]() noexcept {
                (*cb)(ctx, 1234);
              });
        } else if constexpr (event.is_callback) {
          auto [result] = std::tuple{args...};
          op.set_value(result);
        } else if constexpr (event.is_stop) {
          op.set_done();
        }
      }),
      schedule_after(timer.get_scheduler(), 100ms))));

  sync_wait(schedule_after(timer.get_scheduler(), 500ms));
  EXPECT_EQ(1234, late_result);
}

TEST_F(create_basic_sender_test, opaque_callback_ptr_fallback) {
  using safe_callback_t =
      basic_sender_opaque_callback_with_fallback<void (*)(int), int>;

  std::optional<safe_callback_t> safe;

  EXPECT_FALSE(sync_wait(stop_when(
      create_basic_sender<int>([this,
                                &safe](auto event, auto& op, auto&&... args) {
        if constexpr (event.is_start) {
          safe.emplace(safe_callback<int>(op, [](int result) {
                         EXPECT_EQ(1234, result);
                       }).template opaque<safe_callback_t>());
          call_after(
              500ms, [ctx{safe->context()}, cb{safe->callback()}]() noexcept {
                (*cb)(ctx, 1234);
              });
        } else if constexpr (event.is_callback) {
          auto [result] = std::tuple{args...};
          op.set_value(result);
        } else if constexpr (event.is_stop) {
          op.set_done();
        }
      }),
      schedule_after(timer.get_scheduler(), 100ms))));

  sync_wait(schedule_after(timer.get_scheduler(), 500ms));
}

TEST_F(create_basic_sender_test, non_affine_set_value) {
  auto threadId{std::this_thread::get_id()};
  size_t copied{0}, moved{0};
  EXPECT_TRUE(sync_wait(
      create_basic_sender<const Copyable&, Moveable&&>(
          [this, &copied, &moved](auto event, auto& op) {
            if constexpr (event.is_start) {
              call_after(100ms, safe_callback<>(op));
            } else if constexpr (event.is_callback) {
              op.set_value(Copyable{copied}, Moveable{moved});
            }
          }) |
      then([threadId](const Copyable& /* cp */, Moveable&& /* mv */) noexcept {
        EXPECT_NE(threadId, std::this_thread::get_id());
      })));

  EXPECT_EQ(1 + kMsvcCopyPenalty, copied);
  EXPECT_EQ(1 + kMsvcCopyPenalty, moved);
}

TEST_F(create_basic_sender_test, affine_set_value) {
  auto threadId{std::this_thread::get_id()};
  size_t copied{0}, moved{0};
  EXPECT_TRUE(sync_wait(
      create_basic_sender<
          const Copyable&,
          Moveable&&,
          const Copyable*,
          const Moveable*>(
          [this, &copied, &moved](auto event, auto& op) {
            if constexpr (event.is_start) {
              call_after(100ms, safe_callback<>(op));
            } else if constexpr (event.is_callback) {
              Copyable cp{copied};
              Moveable mv{moved};
              op.set_value(cp, std::move(mv), &cp, &mv);
            }
          },
          with_sender_traits<S{.is_always_scheduler_affine = true}>) |
      then([threadId](
               const Copyable& cp,
               Moveable&& mv,
               const Copyable* pc,
               const Moveable* pm) noexcept {
        EXPECT_NE(&cp, pc);
        EXPECT_NE(&mv, pm);
        EXPECT_EQ(threadId, std::this_thread::get_id());
      })));

  EXPECT_EQ(1 + kMsvcCopyPenalty, copied);
  EXPECT_EQ(1 + kMsvcCopyPenalty, moved);
}

#  if !UNIFEX_NO_EXCEPTIONS
TEST_F(create_basic_sender_test, affine_set_value_failure) {
  bool returned{false};
  EXPECT_THROW(
      sync_wait(
          create_basic_sender<const ThrowOnCopy&>(
              [this](auto event, auto& op) {
                if constexpr (event.is_start) {
                  call_after(100ms, safe_callback<>(op));
                } else if constexpr (event.is_callback) {
                  op.set_value(ThrowOnCopy{});
                }
              },
              with_sender_traits<S{.is_always_scheduler_affine = true}>) |
          then([&returned](const ThrowOnCopy& /* tc */) noexcept {
            returned = true;
          })),
      std::runtime_error);

  EXPECT_FALSE(returned);
}
TEST_F(create_basic_sender_test, concurrent_callback_and_stop) {
  for (int i = 0; i < 100; ++i) {
    sync_wait(stop_when(
        on(context.get_scheduler(),
           create_basic_sender<int>([this](auto event, auto& op) {
             if constexpr (event.is_start) {
               call_after(1ms, safe_callback<>(op));
             } else if constexpr (event.is_callback) {
               op.set_value(42);
             } else if constexpr (event.is_stop) {
               op.set_done();
             }
           })),
        schedule_after(timer.get_scheduler(), 1ms)));
  }
}
#  endif

namespace {

// Lock for the operation that lets a test see which threads are waiting for or
// holding it, and run hooks around acquisition and release.
struct observable_lock {
  class guard {
  public:
    explicit guard(observable_lock& lock) noexcept : lock_(lock) {
      if (lock_.before_lock) {
        lock_.before_lock();
      }
      ++lock_.waiting_;
      lock_.mutex_.lock();
      ++lock_.holding_;
      --lock_.waiting_;
      if (lock_.after_lock) {
        lock_.after_lock();
      }
    }

    guard(guard&&) = delete;

    ~guard() {
      --lock_.holding_;
      lock_.mutex_.unlock();
      if (lock_.after_unlock) {
        lock_.after_unlock();
      }
    }

  private:
    observable_lock& lock_;
  };

  auto factory() noexcept {
    return [this]() noexcept {
      return guard{*this};
    };
  }

  // Threads waiting for or holding the lock. An acquiring thread increments
  // holding_ before decrementing waiting_, so reading waiting_ first never
  // misses it.
  [[nodiscard]] int busy() const noexcept {
    const int waiting{waiting_.load()};
    return waiting + holding_.load();
  }

  // Returns once another thread is committed to blocking on the lock held by
  // the caller.
  void wait_for_waiter() const noexcept {
    while (waiting_.load() == 0) {
      std::this_thread::yield();
    }
  }

  // Run by every thread that uses the lock.
  std::function<void()> before_lock, after_lock, after_unlock;

private:
  std::recursive_mutex mutex_;
  std::atomic<int> waiting_{0}, holding_{0};
};

void wait_for(const std::atomic<bool>& flag) noexcept {
  while (!flag) {
    std::this_thread::yield();
  }
}

struct race_context {
  enum class signal { none, value, error, done };

  observable_lock lock;
  inplace_stop_source stop_source;

  std::atomic<int> completions{0};
  signal last{signal::none};
  std::exception_ptr error;
  std::thread::id thread;
  // Threads waiting for or holding `lock` when the receiver was completed.
  int busy{-1};
  // Set once the receiver has returned from its first completion.
  std::atomic<bool> settled{false};

  std::function<void()> on_complete;

  // Completion may be asynchronous, e.g. with scheduler affinity.
  void wait_for_completion() const noexcept {
    while (!settled) {
      std::this_thread::yield();
    }
  }
};

struct race_receiver {
  void set_value() noexcept { complete(race_context::signal::value); }

  void set_error(std::exception_ptr error) noexcept {
    ctx_->error = std::move(error);
    complete(race_context::signal::error);
  }

  void set_done() noexcept { complete(race_context::signal::done); }

  friend inplace_stop_token
  tag_invoke(tag_t<get_stop_token>, const race_receiver& r) noexcept {
    return r.ctx_->stop_source.get_token();
  }

  void complete(race_context::signal signal) noexcept {
    // on_complete() destroys this receiver along with the operation state
    auto* ctx{ctx_};
    ctx->last = signal;
    ctx->thread = std::this_thread::get_id();
    ctx->busy = ctx->lock.busy();
    if (++ctx->completions == 1) {
      ctx->on_complete();
      ctx->settled = true;
    }
  }

  race_context* ctx_;
};

struct affine_race_receiver : race_receiver {
  using scheduler_t =
      decltype(UNIFEX_DECLVAL(single_thread_context&).get_scheduler());

  friend scheduler_t
  tag_invoke(tag_t<get_scheduler>, const affine_race_receiver& r) noexcept {
    return r.scheduler_;
  }

  scheduler_t scheduler_;
};

// Owns the operation state and, like a parent operation would, destroys it as
// soon as the receiver is completed. Heap allocated so that ASAN can detect any
// access after destruction.
template <typename Sender, typename Receiver = race_receiver>
class race_op {
  using op_t = connect_result_t<Sender, Receiver>;

public:
  race_op(Sender&& sender, race_context& ctx)
    : race_op(std::forward<Sender>(sender), race_receiver{&ctx}, ctx) {}

  race_op(Sender&& sender, Receiver receiver, race_context& ctx)
    : op_(new op_t(
          connect(std::forward<Sender>(sender), std::move(receiver)))) {
    ctx.on_complete = [this] {
      op_.reset();
    };
  }

  race_op(race_op&&) = delete;

  void start() noexcept { unifex::start(*op_); }

private:
  std::unique_ptr<op_t> op_;
};

struct no_context {
  auto operator()() const noexcept { return std::tuple{}; }
};

}  // namespace

// A safe callback blocked on the lock while stop() completes the sender keeps
// the operation state alive; whoever releases it last completes the receiver.
// Here the callback is held in the lock until the stop has released it.
TEST_F(create_basic_sender_test, safe_callback_racing_stop_defers_completion) {
  race_context ctx;
  std::function<void()> callback;
  std::thread callback_thread;
  std::atomic<bool> stop_returned{false};

  ctx.lock.after_lock = [&, stop_thread{std::this_thread::get_id()}] {
    if (std::this_thread::get_id() != stop_thread) {
      wait_for(stop_returned);
    }
  };

  race_op race{
      create_basic_sender<>(
          [&](auto event, auto& op) {
            if constexpr (event.is_start) {
              callback = safe_callback<>(op);
            } else if constexpr (event.is_callback) {
              op.set_value();
            } else if constexpr (event.is_stop) {
              callback_thread = std::thread{callback};
              ctx.lock.wait_for_waiter();
              op.set_done();
            }
          },
          no_context{},
          ctx.lock.factory()),
      ctx};

  race.start();
  ctx.stop_source.request_stop();
  stop_returned = true;
  const auto callback_thread_id{callback_thread.get_id()};
  callback_thread.join();

  EXPECT_EQ(1, ctx.completions);
  EXPECT_EQ(race_context::signal::done, ctx.last);
  EXPECT_EQ(0, ctx.busy);
  EXPECT_EQ(callback_thread_id, ctx.thread);
}

// Same race, but the callback leaves before the stop releases the operation:
// the stop then completes the receiver.
TEST_F(
    create_basic_sender_test,
    safe_callback_racing_stop_released_first_completes_on_stop_thread) {
  race_context ctx;
  std::function<void()> callback;
  std::thread callback_thread;
  std::atomic<bool> stopping{false}, callback_returned{false};

  // Delays the stop between unlocking and releasing the operation.
  ctx.lock.after_unlock = [&, stop_thread{std::this_thread::get_id()}] {
    if (stopping && std::this_thread::get_id() == stop_thread) {
      wait_for(callback_returned);
    }
  };

  race_op race{
      create_basic_sender<>(
          [&](auto event, auto& op) {
            if constexpr (event.is_start) {
              callback = safe_callback<>(op);
            } else if constexpr (event.is_callback) {
              op.set_value();
            } else if constexpr (event.is_stop) {
              stopping = true;
              callback_thread = std::thread{[&] {
                callback();
                callback_returned = true;
              }};
              ctx.lock.wait_for_waiter();
              op.set_done();
            }
          },
          no_context{},
          ctx.lock.factory()),
      ctx};

  race.start();
  ctx.stop_source.request_stop();
  callback_thread.join();

  EXPECT_EQ(1, ctx.completions);
  EXPECT_EQ(race_context::signal::done, ctx.last);
  EXPECT_EQ(0, ctx.busy);
  EXPECT_EQ(std::this_thread::get_id(), ctx.thread);
}

// With scheduler affinity, the completion deferred to the racing callback is
// still delivered on the receiver's scheduler, not on the callback's thread.
TEST_F(
    create_basic_sender_test,
    affine_safe_callback_racing_stop_completes_on_scheduler) {
  race_context ctx;
  std::function<void()> callback;
  std::thread callback_thread;
  std::atomic<bool> stop_returned{false};

  ctx.lock.after_lock = [&, stop_thread{std::this_thread::get_id()}] {
    if (std::this_thread::get_id() != stop_thread) {
      wait_for(stop_returned);
    }
  };

  race_op race{
      create_basic_sender<>(
          [&](auto event, auto& op) {
            if constexpr (event.is_start) {
              callback = safe_callback<>(op);
            } else if constexpr (event.is_callback) {
              op.set_value();
            } else if constexpr (event.is_stop) {
              callback_thread = std::thread{callback};
              ctx.lock.wait_for_waiter();
              op.set_done();
            }
          },
          no_context{},
          ctx.lock.factory(),
          with_sender_traits<S{.is_always_scheduler_affine = true}>),
      affine_race_receiver{{&ctx}, context.get_scheduler()},
      ctx};

  race.start();
  ctx.stop_source.request_stop();
  stop_returned = true;
  const auto callback_thread_id{callback_thread.get_id()};
  callback_thread.join();
  ctx.wait_for_completion();

  EXPECT_EQ(1, ctx.completions);
  EXPECT_EQ(race_context::signal::done, ctx.last);
  EXPECT_EQ(0, ctx.busy);
  EXPECT_EQ(context.get_thread_id(), ctx.thread);
  EXPECT_NE(callback_thread_id, ctx.thread);
}

TEST_F(
    create_basic_sender_test, safe_callback_racing_callback_defers_completion) {
  race_context ctx;
  std::function<void()> callback, errback;
  std::thread errback_thread;
  bool had_errback{false};
  std::atomic<bool> callback_returned{false};

  ctx.lock.after_lock = [&, callback_thread{std::this_thread::get_id()}] {
    if (std::this_thread::get_id() != callback_thread) {
      wait_for(callback_returned);
    }
  };

  race_op race{
      create_basic_sender<>(
          [&](auto event, auto& op) {
            if constexpr (event.is_start) {
              callback = safe_callback<>(op);
              errback = safe_errback<>(op);
            } else if constexpr (event.is_callback) {
              errback_thread = std::thread{errback};
              ctx.lock.wait_for_waiter();
              op.set_value();
            } else if constexpr (event.is_errback) {
              had_errback = true;
            }
          },
          no_context{},
          ctx.lock.factory()),
      ctx};

  race.start();
  callback();
  callback_returned = true;
  const auto errback_thread_id{errback_thread.get_id()};
  errback_thread.join();

  EXPECT_EQ(1, ctx.completions);
  EXPECT_EQ(race_context::signal::value, ctx.last);
  EXPECT_EQ(0, ctx.busy);
  EXPECT_EQ(errback_thread_id, ctx.thread);
  EXPECT_FALSE(had_errback);
}

// Same as above through the C-style interface; the fallback must not delay
// completion of the receiver.
TEST_F(
    create_basic_sender_test,
    opaque_safe_callback_racing_stop_defers_completion) {
  using callback_t =
      basic_sender_opaque_callback_with_fallback<std::function<void()>>;

  race_context ctx;
  std::optional<callback_t> preserved;
  std::thread callback_thread;
  int completions_before_fallback{-1};
  std::atomic<bool> stop_returned{false};

  ctx.lock.after_lock = [&, stop_thread{std::this_thread::get_id()}] {
    if (std::this_thread::get_id() != stop_thread) {
      wait_for(stop_returned);
    }
  };

  race_op race{
      create_basic_sender<>(
          [&](auto event, auto& op) {
            if constexpr (event.is_start) {
              preserved.emplace(safe_callback<>(op, [&] {
                                  completions_before_fallback = ctx.completions;
                                }).template opaque<callback_t>());
            } else if constexpr (event.is_callback) {
              op.set_value();
            } else if constexpr (event.is_stop) {
              callback_thread = std::thread{
                  [&] { (*preserved->callback())(preserved->context()); }};
              ctx.lock.wait_for_waiter();
              op.set_done();
            }
          },
          no_context{},
          ctx.lock.factory()),
      ctx};

  race.start();
  ctx.stop_source.request_stop();
  stop_returned = true;
  const auto callback_thread_id{callback_thread.get_id()};
  callback_thread.join();

  EXPECT_EQ(1, ctx.completions);
  EXPECT_EQ(race_context::signal::done, ctx.last);
  EXPECT_EQ(0, ctx.busy);
  EXPECT_EQ(callback_thread_id, ctx.thread);
  EXPECT_EQ(1, completions_before_fallback);
}

TEST_F(create_basic_sender_test, safe_callback_racing_stop_stress) {
  for (int i{0}; i < 200; ++i) {
    race_context ctx;
    std::function<void()> callback;

    race_op race{
        create_basic_sender<>([&](auto event, auto& op) {
          if constexpr (event.is_start) {
            callback = safe_callback<>(op);
          } else if constexpr (event.is_callback) {
            op.set_value();
          } else if constexpr (event.is_stop) {
            op.set_done();
          }
        }),
        ctx};

    race.start();

    std::atomic<bool> go{false};
    std::thread callback_thread{[&] {
      while (!go) {
        std::this_thread::yield();
      }
      callback();
    }};
    go = true;
    ctx.stop_source.request_stop();
    callback_thread.join();

    EXPECT_EQ(1, ctx.completions);
  }
}

#  if !UNIFEX_NO_EXCEPTIONS
// The exception escaping start() must complete the sender in the same critical
// section; a stop request waiting for the lock then finds it finished.
TEST_F(create_basic_sender_test, throwing_start_racing_stop_completes_once) {
  race_context ctx;
  std::thread stop_thread;
  std::atomic<bool> thrown{false}, stop_returned{false};
  bool stopped{false};

  // Lets the stop request win any race for the lock after the throw.
  ctx.lock.before_lock = [&, start_thread{std::this_thread::get_id()}] {
    if (thrown && std::this_thread::get_id() == start_thread) {
      wait_for(stop_returned);
    }
  };

  race_op race{
      create_basic_sender<>(
          [&](auto event, auto& /* op */) {
            if constexpr (event.is_start) {
              stop_thread = std::thread{[&] {
                ctx.stop_source.request_stop();
                stop_returned = true;
              }};
              ctx.lock.wait_for_waiter();
              thrown = true;
              throw std::runtime_error("start failed");
            } else if constexpr (event.is_stop) {
              stopped = true;
            }
          },
          no_context{},
          ctx.lock.factory()),
      ctx};

  race.start();
  stop_thread.join();

  EXPECT_EQ(1, ctx.completions);
  EXPECT_EQ(race_context::signal::error, ctx.last);
  EXPECT_THROW(std::rethrow_exception(ctx.error), std::runtime_error);
  EXPECT_FALSE(stopped);
}

TEST_F(
    create_basic_sender_test,
    throwing_start_racing_safe_callback_completes_once) {
  race_context ctx;
  std::thread callback_thread;
  std::atomic<bool> thrown{false}, callback_returned{false};
  bool had_callback{false};

  // Lets the callback win any race for the lock after the throw.
  ctx.lock.before_lock = [&, start_thread{std::this_thread::get_id()}] {
    if (thrown && std::this_thread::get_id() == start_thread) {
      wait_for(callback_returned);
    }
  };

  race_op race{
      create_basic_sender<>(
          [&](auto event, auto& op) {
            if constexpr (event.is_start) {
              callback_thread = std::thread{[&, callback{safe_callback<>(op)}] {
                callback();
                callback_returned = true;
              }};
              ctx.lock.wait_for_waiter();
              thrown = true;
              throw std::runtime_error("start failed");
            } else if constexpr (event.is_callback) {
              had_callback = true;
              op.set_value();
            }
          },
          no_context{},
          ctx.lock.factory()),
      ctx};

  race.start();
  callback_thread.join();

  EXPECT_EQ(1, ctx.completions);
  EXPECT_EQ(race_context::signal::error, ctx.last);
  EXPECT_THROW(std::rethrow_exception(ctx.error), std::runtime_error);
  EXPECT_EQ(0, ctx.busy);
  EXPECT_FALSE(had_callback);
}
#  endif

#endif
