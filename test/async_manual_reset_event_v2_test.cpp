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

#include <unifex/v2/async_manual_reset_event.hpp>

#include <unifex/any_scheduler.hpp>
#include <unifex/inline_scheduler.hpp>
#include <unifex/inplace_stop_token.hpp>
#include <unifex/sender_concepts.hpp>
#include <unifex/single_thread_context.hpp>
#include <unifex/sync_wait.hpp>
#include <unifex/then.hpp>
#include <unifex/with_query_value.hpp>

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include <exception>
#include <memory>
#include <stdexcept>
#include <thread>

using testing::_;
using testing::Invoke;
using unifex::connect;
using unifex::get_scheduler;
using unifex::get_stop_token;
using unifex::inline_scheduler;
using unifex::inplace_stop_source;
using unifex::inplace_stop_token;
using unifex::schedule;
using unifex::single_thread_context;
using unifex::start;
using unifex::sync_wait;
using unifex::tag_t;
using unifex::then;
using unifex::with_query_value;
using unifex::v2::async_manual_reset_event;

namespace {

struct mock_receiver_impl {
  MOCK_METHOD(void, set_value, (), ());
  MOCK_METHOD(void, set_error, (std::exception_ptr), (noexcept));
};

// mock_receiver_impl cannot be used directly as a receiver because the MOCK
// macros make the type non-movable, non-copyable. Receivers must be movable.
struct mock_receiver {
  mock_receiver(inline_scheduler& scheduler)
    : impl(std::make_unique<mock_receiver_impl>())
    , scheduler(&scheduler) {}

  void set_value() { impl->set_value(); }

  void set_error(std::exception_ptr e) noexcept { impl->set_error(e); }

  void set_done() noexcept { std::terminate(); }

  std::unique_ptr<mock_receiver_impl> impl;
  inline_scheduler* scheduler;

  friend inline_scheduler
  tag_invoke(tag_t<get_scheduler>, const mock_receiver& self) noexcept {
    return *self.scheduler;
  }
};

// Receiver with a stoppable token, for cancellation tests.
struct stoppable_mock_receiver_impl {
  MOCK_METHOD(void, set_value, (), ());
  MOCK_METHOD(void, set_done, (), (noexcept));
  MOCK_METHOD(void, set_error, (std::exception_ptr), (noexcept));
};

struct stoppable_mock_receiver {
  stoppable_mock_receiver(inline_scheduler& sched, inplace_stop_source& ss)
    : impl(std::make_unique<stoppable_mock_receiver_impl>())
    , scheduler(&sched)
    , stopSource(&ss) {}

  void set_value() { impl->set_value(); }
  void set_error(std::exception_ptr e) noexcept { impl->set_error(e); }
  void set_done() noexcept { impl->set_done(); }

  std::unique_ptr<stoppable_mock_receiver_impl> impl;
  inline_scheduler* scheduler;
  inplace_stop_source* stopSource;

  friend inline_scheduler tag_invoke(
      tag_t<get_scheduler>, const stoppable_mock_receiver& self) noexcept {
    return *self.scheduler;
  }

  friend inplace_stop_token tag_invoke(
      tag_t<get_stop_token>, const stoppable_mock_receiver& self) noexcept {
    return self.stopSource->get_token();
  }
};

// Thread-safe receiver for concurrent tests (GMock is not thread-safe).
struct atomic_receiver {
  std::atomic<int>& value_count;
  std::atomic<int>& done_count;
  inline_scheduler scheduler;
  inplace_stop_token token;

  void set_value() noexcept { value_count.fetch_add(1); }
  void set_done() noexcept { done_count.fetch_add(1); }
  void set_error(std::exception_ptr) noexcept { std::terminate(); }

  friend inline_scheduler
  tag_invoke(tag_t<get_scheduler>, const atomic_receiver& r) noexcept {
    return r.scheduler;
  }

  friend inplace_stop_token
  tag_invoke(tag_t<get_stop_token>, const atomic_receiver& r) noexcept {
    return r.token;
  }
};

}  // namespace

struct async_manual_reset_event_v2_test : testing::Test {
  inline_scheduler scheduler;
  mock_receiver receiver{scheduler};
  mock_receiver_impl& receiverImpl = *receiver.impl;
};

TEST_F(
    async_manual_reset_event_v2_test,
    default_constructor_leaves_baton_unready) {
  async_manual_reset_event evt;

  EXPECT_FALSE(evt.ready());
}

TEST_F(async_manual_reset_event_v2_test, can_construct_initially_ready_baton) {
  async_manual_reset_event evt{true};

  EXPECT_TRUE(evt.ready());
}

TEST_F(async_manual_reset_event_v2_test, set_makes_unready_baton_ready) {
  async_manual_reset_event evt;

  evt.set();

  EXPECT_TRUE(evt.ready());
}

TEST_F(
    async_manual_reset_event_v2_test,
    sender_completes_after_set_when_connected_to_unready_baton) {
  async_manual_reset_event evt;

  auto op = connect(evt.async_wait(), std::move(receiver));

  {
    EXPECT_CALL(receiverImpl, set_value()).Times(0);
    EXPECT_CALL(receiverImpl, set_error(_)).Times(0);

    start(op);
  }

  EXPECT_CALL(receiverImpl, set_value()).Times(1);
  EXPECT_CALL(receiverImpl, set_error(_)).Times(0);

  evt.set();
}

TEST_F(
    async_manual_reset_event_v2_test,
    sender_completes_inline_when_connected_to_ready_baton) {
  async_manual_reset_event evt{true};

  auto op = connect(evt.async_wait(), std::move(receiver));

  EXPECT_CALL(receiverImpl, set_value()).Times(1);
  EXPECT_CALL(receiverImpl, set_error(_)).Times(0);

  start(op);
}

TEST_F(
    async_manual_reset_event_v2_test,
    ready_wait_releases_type_erased_reschedule_operation) {
  unifex::any_scheduler erasedScheduler{scheduler};
  async_manual_reset_event evt{true};

  auto op = connect(
      with_query_value(evt.async_wait(), get_scheduler, erasedScheduler),
      std::move(receiver));
  EXPECT_CALL(receiverImpl, set_value()).Times(1);
  EXPECT_CALL(receiverImpl, set_error(_)).Times(0);

  start(op);
}

TEST_F(
    async_manual_reset_event_v2_test,
    signalled_wait_releases_type_erased_reschedule_operation) {
  unifex::any_scheduler erasedScheduler{scheduler};
  async_manual_reset_event evt;

  auto op = connect(
      with_query_value(evt.async_wait(), get_scheduler, erasedScheduler),
      std::move(receiver));
  EXPECT_CALL(receiverImpl, set_value()).Times(0);
  EXPECT_CALL(receiverImpl, set_error(_)).Times(0);

  start(op);

  EXPECT_CALL(receiverImpl, set_value()).Times(1);
  evt.set();
}

TEST_F(
    async_manual_reset_event_v2_test,
    cancelled_wait_completes_done_with_type_erased_scheduler) {
  unifex::any_scheduler erasedScheduler{scheduler};
  async_manual_reset_event evt;
  inplace_stop_source stopSource;
  stoppable_mock_receiver recv{scheduler, stopSource};
  auto& impl = *recv.impl;

  auto op = connect(
      with_query_value(evt.async_wait(), get_scheduler, erasedScheduler),
      std::move(recv));
  EXPECT_CALL(impl, set_value()).Times(0);
  EXPECT_CALL(impl, set_error(_)).Times(0);
  EXPECT_CALL(impl, set_done()).Times(0);

  start(op);

  EXPECT_CALL(impl, set_done()).Times(1);
  stopSource.request_stop();
}

#if !UNIFEX_NO_EXCEPTIONS
TEST_F(
    async_manual_reset_event_v2_test,
    exception_from_set_value_sent_to_set_error) {
  async_manual_reset_event evt{true};

  auto op = connect(evt.async_wait(), std::move(receiver));

  EXPECT_CALL(receiverImpl, set_value()).WillOnce(Invoke([]() -> void {
    throw std::runtime_error("from set_value()");
  }));

  EXPECT_CALL(receiverImpl, set_error(_))
      .WillOnce(Invoke([](std::exception_ptr eptr) noexcept {
        try {
          std::rethrow_exception(eptr);
        } catch (const std::runtime_error& e) {
          EXPECT_STREQ(e.what(), "from set_value()");
        }
      }));

  start(op);
}
#endif

template <typename Scheduler>
static std::thread::id getThreadId(Scheduler& scheduler) {
  return sync_wait(then(
                       schedule(scheduler),
                       [] { return std::this_thread::get_id(); }))
      .value();
}

TEST_F(
    async_manual_reset_event_v2_test,
    set_value_reschedules_when_invoked_from_async_wait) {
  single_thread_context thread;
  auto scheduler = thread.get_scheduler();

  const auto expectedThreadId = getThreadId(scheduler);

  ASSERT_NE(expectedThreadId, std::this_thread::get_id());

  async_manual_reset_event evt{true};

  auto actualThreadId =
      sync_wait(
          then(
              with_query_value(evt.async_wait(), get_scheduler, scheduler),
              [] { return std::this_thread::get_id(); }))
          .value();

  EXPECT_EQ(expectedThreadId, actualThreadId);
}

TEST_F(
    async_manual_reset_event_v2_test,
    set_value_reschedules_when_invoked_from_set) {
  single_thread_context thread;
  auto scheduler = thread.get_scheduler();

  const auto expectedThreadId = getThreadId(scheduler);

  ASSERT_NE(expectedThreadId, std::this_thread::get_id());

  async_manual_reset_event evt1, evt2;

  auto op = connect(
      with_query_value(evt1.async_wait(), get_scheduler, scheduler),
      std::move(receiver));

  start(op);

  std::thread::id actualThreadId{};

  EXPECT_CALL(receiverImpl, set_value())
      .WillOnce(Invoke([&actualThreadId, &evt2] {
        actualThreadId = std::this_thread::get_id();
        evt2.set();
      }));

  evt1.set();

  sync_wait(evt2.async_wait());

  EXPECT_EQ(expectedThreadId, actualThreadId);
}

TEST_F(
    async_manual_reset_event_v2_test,
    set_value_ignores_the_receivers_stop_token_when_rescheduling) {
  inplace_stop_source stopSource;

  stopSource.request_stop();

  single_thread_context thread;
  auto scheduler = thread.get_scheduler();

  const auto expectedThreadId = getThreadId(scheduler);

  ASSERT_NE(expectedThreadId, std::this_thread::get_id());

  async_manual_reset_event evt{true};

  auto actualThreadId = sync_wait(then(
      with_query_value(
          with_query_value(evt.async_wait(), get_scheduler, scheduler),
          get_stop_token,
          stopSource.get_token()),
      [] { return std::this_thread::get_id(); }));

  ASSERT_TRUE(actualThreadId);
  EXPECT_EQ(expectedThreadId, *actualThreadId);
}

TEST_F(async_manual_reset_event_v2_test, reset_makes_ready_baton_unready) {
  async_manual_reset_event evt;

  evt.set();
  ASSERT_TRUE(evt.ready());

  evt.reset();
  EXPECT_FALSE(evt.ready());
}

TEST_F(async_manual_reset_event_v2_test, reset_on_unready_is_noop) {
  async_manual_reset_event evt;

  evt.reset();
  EXPECT_FALSE(evt.ready());
}

TEST_F(async_manual_reset_event_v2_test, set_on_already_signalled_is_noop) {
  async_manual_reset_event evt;

  evt.set();
  ASSERT_TRUE(evt.ready());

  evt.set();
  EXPECT_TRUE(evt.ready());
}

TEST_F(async_manual_reset_event_v2_test, reset_with_pending_waiters_is_noop) {
  // When a waiter is pending, signalled_ is false.
  // reset() CAS(true, false) fails silently and the waiter
  // remains pending.
  async_manual_reset_event evt;

  auto op = connect(evt.async_wait(), std::move(receiver));

  {
    EXPECT_CALL(receiverImpl, set_value()).Times(0);
    EXPECT_CALL(receiverImpl, set_error(_)).Times(0);

    start(op);
  }

  evt.reset();
  EXPECT_FALSE(evt.ready());

  EXPECT_CALL(receiverImpl, set_value());
  EXPECT_CALL(receiverImpl, set_error(_)).Times(0);

  evt.set();
}

TEST_F(async_manual_reset_event_v2_test, set_reset_set_cycle) {
  // Full lifecycle: set → reset → wait → set again.
  async_manual_reset_event evt;

  evt.set();
  ASSERT_TRUE(evt.ready());

  evt.reset();
  ASSERT_FALSE(evt.ready());

  auto op = connect(evt.async_wait(), std::move(receiver));

  {
    EXPECT_CALL(receiverImpl, set_value()).Times(0);
    EXPECT_CALL(receiverImpl, set_error(_)).Times(0);

    start(op);
  }

  EXPECT_CALL(receiverImpl, set_value());
  EXPECT_CALL(receiverImpl, set_error(_)).Times(0);

  evt.set();
  EXPECT_TRUE(evt.ready());
}

TEST_F(async_manual_reset_event_v2_test, multiple_waiters_all_complete) {
  // Exercises the intrusive waiter list with more than one entry.
  async_manual_reset_event evt;

  mock_receiver r1{scheduler}, r2{scheduler}, r3{scheduler};
  auto& impl1 = *r1.impl;
  auto& impl2 = *r2.impl;
  auto& impl3 = *r3.impl;

  auto op1 = connect(evt.async_wait(), std::move(r1));
  auto op2 = connect(evt.async_wait(), std::move(r2));
  auto op3 = connect(evt.async_wait(), std::move(r3));

  {
    EXPECT_CALL(impl1, set_value()).Times(0);
    EXPECT_CALL(impl2, set_value()).Times(0);
    EXPECT_CALL(impl3, set_value()).Times(0);

    start(op1);
    start(op2);
    start(op3);
  }

  EXPECT_CALL(impl1, set_value());
  EXPECT_CALL(impl2, set_value());
  EXPECT_CALL(impl3, set_value());

  evt.set();
}

TEST_F(async_manual_reset_event_v2_test, concurrent_set_and_wait) {
  // Exercises the race between set() and start(): either
  // set() runs first (immediate completion in start) or
  // the waiter is pushed first and then drained by set().
  for (int i = 0; i < 100; ++i) {
    async_manual_reset_event evt;

    std::thread setter([&] { evt.set(); });

    sync_wait(evt.async_wait());

    setter.join();
    EXPECT_TRUE(evt.ready());
  }
}

// --- Cancellation tests ---

TEST_F(async_manual_reset_event_v2_test, cancel_while_waiting) {
  // Waiter is enqueued on an unready event, then stop is requested.
  // The waiter is removed from the queue and completes with set_done.
  async_manual_reset_event evt;
  inplace_stop_source stopSource;
  stoppable_mock_receiver recv{scheduler, stopSource};
  auto& impl = *recv.impl;

  auto op = connect(evt.async_wait(), std::move(recv));

  {
    EXPECT_CALL(impl, set_value()).Times(0);
    EXPECT_CALL(impl, set_done()).Times(0);

    start(op);
  }

  EXPECT_CALL(impl, set_done());

  stopSource.request_stop();
}

TEST_F(async_manual_reset_event_v2_test, cancel_then_set_is_noop) {
  // After cancellation removes the waiter, a subsequent set()
  // should not trigger any additional completion.
  async_manual_reset_event evt;
  inplace_stop_source stopSource;
  stoppable_mock_receiver recv{scheduler, stopSource};
  auto& impl = *recv.impl;

  auto op = connect(evt.async_wait(), std::move(recv));
  start(op);

  EXPECT_CALL(impl, set_done());

  stopSource.request_stop();

  // set() should not produce any further completion.
  evt.set();
}

TEST_F(async_manual_reset_event_v2_test, set_before_cancel) {
  // set() completes the waiter with set_value before stop is
  // requested.  The late stop request is a no-op.
  async_manual_reset_event evt;
  inplace_stop_source stopSource;
  stoppable_mock_receiver recv{scheduler, stopSource};
  auto& impl = *recv.impl;

  auto op = connect(evt.async_wait(), std::move(recv));
  start(op);

  EXPECT_CALL(impl, set_value());

  evt.set();

  // Cancel after set — too late, already completed with set_value.
  stopSource.request_stop();
}

TEST_F(async_manual_reset_event_v2_test, cancel_one_among_multiple) {
  // Three waiters: cancel the middle one, then set() completes
  // the remaining two.  Exercises try_remove on an interior
  // queue element while other waiters remain.
  async_manual_reset_event evt;
  inplace_stop_source stopSource;

  mock_receiver r1{scheduler};
  stoppable_mock_receiver r2{scheduler, stopSource};
  mock_receiver r3{scheduler};
  auto& impl1 = *r1.impl;
  auto& impl2 = *r2.impl;
  auto& impl3 = *r3.impl;

  auto op1 = connect(evt.async_wait(), std::move(r1));
  auto op2 = connect(evt.async_wait(), std::move(r2));
  auto op3 = connect(evt.async_wait(), std::move(r3));

  start(op1);
  start(op2);
  start(op3);

  // Cancel only the second waiter.
  EXPECT_CALL(impl2, set_done());

  stopSource.request_stop();

  // set() completes the remaining waiters.
  EXPECT_CALL(impl1, set_value());
  EXPECT_CALL(impl3, set_value());

  evt.set();
}

TEST_F(async_manual_reset_event_v2_test, stop_requested_before_start_unready) {
  // Stop already requested before start().  With StopsEarly=false,
  // the nested op starts (enqueues), then stop() is called
  // immediately after start() returns.
  async_manual_reset_event evt;
  inplace_stop_source stopSource;
  stopSource.request_stop();

  stoppable_mock_receiver recv{scheduler, stopSource};
  auto& impl = *recv.impl;

  auto op = connect(evt.async_wait(), std::move(recv));

  EXPECT_CALL(impl, set_done());

  start(op);
}

TEST_F(async_manual_reset_event_v2_test, stop_requested_before_start_ready) {
  // Stop already requested but event is signalled.  The fast path
  // in start() completes with set_value before stop() runs —
  // try_complete wins for the normal path.
  async_manual_reset_event evt{true};
  inplace_stop_source stopSource;
  stopSource.request_stop();

  stoppable_mock_receiver recv{scheduler, stopSource};
  auto& impl = *recv.impl;

  auto op = connect(evt.async_wait(), std::move(recv));

  EXPECT_CALL(impl, set_value());

  start(op);
}

TEST_F(async_manual_reset_event_v2_test, concurrent_cancel_and_set) {
  // Races set() against request_stop() on separate threads.
  // Exactly one of set_value / set_done must be called per iteration.
  for (int i = 0; i < 100; ++i) {
    async_manual_reset_event evt;
    inplace_stop_source stopSource;
    std::atomic<int> value_count{0}, done_count{0};

    atomic_receiver recv{
        value_count, done_count, scheduler, stopSource.get_token()};

    auto op = connect(evt.async_wait(), std::move(recv));
    start(op);

    std::thread setter([&] { evt.set(); });
    std::thread canceller([&] { stopSource.request_stop(); });

    setter.join();
    canceller.join();

    EXPECT_EQ(value_count.load() + done_count.load(), 1);
  }
}
