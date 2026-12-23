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
#pragma once

#include <unifex/get_stop_token.hpp>
#include <unifex/manual_lifetime_union.hpp>
#include <unifex/receiver_concepts.hpp>
#include <unifex/sender_concepts.hpp>
#include <unifex/spin_wait.hpp>
#include <unifex/stop_token_concepts.hpp>

#include <unifex/detail/prologue.hpp>

#include <atomic>
#include <new>
#include <thread>

namespace unifex {
namespace _cancellable {

template <typename NestedOp>
struct _op {
  enum state : uint8_t {
    stopped = 1,
    started = 2,
    completed = 4,
    non_stop = 8,
    // start() is delivering a stop that arrived during the nested start(),
    // and still touches *this when that stop() returns.
    deferring_stop = 16
  };

  // Handshake between stop_type::start() and a completion that runs before
  // start() has set `started`. Such a completion may destroy the operation as
  // soon as try_complete() returns, so they coordinate through an atomic on
  // start()'s stack frame rather than through *this.
  enum handoff : uint8_t {
    starter_claimed = 1,    // start() will still touch *this
    completer_claimed = 2,  // the completion claimed first; start() must not
    starter_done = 4,       // start() no longer touches *this
    completer_done = 8,     // the completion no longer touches the handoff
    completer_inline = 16   // completed inside start()'s deferred stop(), on
                            // start()'s thread; start() must not touch *this
  };

  struct handoff_state {
    std::atomic<uint8_t> bits{0};
    // Written before `deferring_stop` is set; read only by a completion that
    // sees `deferring_stop`.
    std::thread::id starter;
  };

  // NestedOp is embedded in aligned storage rather than used as a base
  // class, working around a clang 19 bug where guaranteed copy elision
  // is not applied for base-class initialization from a prvalue.
  // non_stop_type is standard-layout (byte array + atomic, no bases),
  // so its address equals the address of its first member — the
  // embedded NestedOp — enabling try_complete() to recover the
  // non_stop_type pointer via reinterpret_cast.

  struct non_stop_type {
    template <typename Sender, typename Receiver>
    explicit non_stop_type(
        Sender&& nested_sender,
        Receiver&& receiver,
        uint8_t state =
            non_stop) noexcept(is_nothrow_connectable_v<Sender, Receiver>)
      : state_(state) {
      ::new (nested_op_storage_) NestedOp(
          unifex::connect(
              std::forward<decltype(nested_sender)>(nested_sender),
              std::forward<decltype(receiver)>(receiver),
              std::true_type{}));
    }

    ~non_stop_type() { std::destroy_at(&nested_op()); }

    NestedOp& nested_op() noexcept {
      return *std::launder(reinterpret_cast<NestedOp*>(nested_op_storage_));
    }

    void start() noexcept { unifex::start(nested_op()); }

    alignas(
        alignof(NestedOp)) unsigned char nested_op_storage_[sizeof(NestedOp)];
    std::atomic<uint8_t> state_;
  };

  struct stop_type : non_stop_type {
    using non_stop_type::non_stop_type;

    void start() noexcept {
      handoff_state handoff;
      handoff_ = &handoff;

      unifex::start(this->nested_op());

      // A completion that ran before this point, on this thread inside
      // unifex::start() above or on another thread since, may already have
      // destroyed *this, so check the stack-local handoff first.
      if (handoff.bits.fetch_or(starter_claimed, std::memory_order_acq_rel) &
          completer_claimed) {
        return;
      }

      // From here until starter_done, a completion that has not seen
      // `started` waits in try_complete(), so *this outlives this update.
      // A stop that arrived during the nested start() is delivered below;
      // `deferring_stop` is set in the same update, so a completion that
      // races that stop() also waits.
      auto state = this->state_.load(std::memory_order_relaxed);
      uint8_t desired;
      do {
        desired = state | started;
        if (state == stopped) {
          handoff.starter = std::this_thread::get_id();
          desired |= deferring_stop;
        }
      } while (!this->state_.compare_exchange_weak(
          state,
          desired,
          std::memory_order_acq_rel,
          std::memory_order_acquire));

      if (state == stopped) {
        this->nested_op().stop();
        // A completion inside that stop(), on this thread, may have destroyed
        // *this.
        if (handoff.bits.load(std::memory_order_acquire) & completer_inline) {
          return;
        }
        // A completion that sees `deferring_stop` cleared does not wait, so
        // *this must not be touched after this update.
        if (this->state_.fetch_and(
                static_cast<uint8_t>(~deferring_stop),
                std::memory_order_acq_rel) &
            completed) {
          release_completion(handoff);
        }
      } else if (state & completed) {
        release_completion(handoff);
      }
    }

    // A completion is waiting for us. Release it, then wait until it has
    // finished with the handoff before the handoff goes out of scope.
    static void release_completion(handoff_state& handoff) noexcept {
      handoff.bits.fetch_or(starter_done, std::memory_order_acq_rel);
      for (spin_wait spin; (handoff.bits.load(std::memory_order_acquire) &
                            completer_done) == 0;) {
        spin.wait();
      }
    }

    void stop() noexcept = delete;

    ~stop_type() {
      if (auto state = this->state_.load(std::memory_order_acquire);
          (state & completed) == 0 && (state & started) != 0) {
        (*this->cleanup_)(this);
      }
    }

    void (*cleanup_)(stop_type*) noexcept = [](stop_type*) noexcept {
    };
    // Points into start()'s stack frame while it runs. A completion reads it
    // only before `started` is set (during start(), or after a stop that came
    // before start(), when it is still null) or while `deferring_stop` is set.
    handoff_state* handoff_{nullptr};
  };

  struct stop_callback {
    void operator()() noexcept {
      if (auto state = op_->state_.fetch_or(stopped, std::memory_order_acq_rel);
          state == started /* neither stopped nor completed are set! */) {
        op_->nested_op().stop();
      }
    }

    stop_type* op_;
  };

  template <typename StopToken, bool StopsEarly>
  struct type;
};

template <typename NestedOp>
bool try_complete(NestedOp* self) noexcept {
  using op = _op<NestedOp>;

  // non_stop_type is standard-layout; its first member (nested_op_storage_)
  // is at offset 0, and self points to the NestedOp constructed there.
  auto* non_stop =
      std::launder(reinterpret_cast<typename op::non_stop_type*>(self));

  auto state =
      non_stop->state_.fetch_or(op::completed, std::memory_order_acq_rel);

  if ((state & op::completed) != 0) {
    return false;
  }

  if ((state & op::non_stop) == 0) {
    auto* stop_self{static_cast<typename op::stop_type*>(non_stop)};
#if defined(__GNUC__)
#  pragma GCC diagnostic push
#  pragma GCC diagnostic ignored "-Warray-bounds"
#endif
    if (!(state & op::started) || (state & op::deferring_stop)) {
      // start() is still running (or the op was stopped before it began).
      // If start() has already claimed the handoff, it will still touch
      // *this, so wait for it before returning: our caller may destroy the
      // operation as soon as we return true. A completion that the deferred
      // stop() delivers synchronously on start()'s own thread must not wait:
      // start() is below it on the stack. (A completion inside the nested
      // start() never sees `deferring_stop`, so it takes the claim path and
      // does not wait either.)
      if (auto* handoff = stop_self->handoff_) {
        if ((state & op::deferring_stop) &&
            handoff->starter == std::this_thread::get_id()) {
          handoff->bits.fetch_or(
              op::completer_inline, std::memory_order_release);
        } else if (
            handoff->bits.fetch_or(
                op::completer_claimed, std::memory_order_acq_rel) &
            op::starter_claimed) {
          for (spin_wait spin; (handoff->bits.load(std::memory_order_acquire) &
                                op::starter_done) == 0;) {
            spin.wait();
          }
          handoff->bits.fetch_or(op::completer_done, std::memory_order_acq_rel);
        }
      }
    }

    // This line never executes if used with a non-stop token.
    (*stop_self->cleanup_)(stop_self);
#if defined(__GNUC__)
#  pragma GCC diagnostic pop
#endif
  }

  return true;
}

template <typename NestedOp>
template <typename StopToken, bool StopsEarly>
struct _op<NestedOp>::type : _op<NestedOp>::stop_type {
  using op = _op<NestedOp>;
  using stop_callback_t =
      typename StopToken::template callback_type<op::stop_callback>;

  template <typename Sender, typename Receiver>
  explicit type(
      Sender&& nested_sender,
      Receiver&& receiver,
      StopToken token) noexcept(is_nothrow_connectable_v<Sender, Receiver>)
    : op::stop_type(
          std::forward<Sender>(nested_sender),
          std::forward<Receiver>(receiver),
          0) {
    stop_.template construct<StopToken>(std::move(token));
  }

  void start() noexcept {
    auto token{stop_.template get<StopToken>()};
    stop_.template destruct<StopToken>();
    stop_.template construct<stop_callback_t>(token, op::stop_callback{this});

    this->cleanup_ = [](stop_type* self) noexcept {
      static_cast<type*>(self)->stop_.template destruct<stop_callback_t>();
    };

    if constexpr (StopsEarly) {
      if (this->state_.load(std::memory_order_acquire) & stopped) {
        this->nested_op().stop();
        return;
      }
    }

    op::stop_type::start();
  }

  manual_lifetime_union<StopToken, stop_callback_t> stop_;
};

// The nested operation must provide a nothrow stop(), and that stop() must not
// wait for a completion running on another thread to finish: a stop that
// start() delivers holds such a completion off until stop() returns.
template <typename Sender, bool StopsEarly = false>
class cancellable : public sender_traits<Sender> {
public:
  explicit cancellable(
      Sender&& sender,
      std::bool_constant<StopsEarly> =
          {}) noexcept(std::is_nothrow_move_constructible_v<Sender>)
    : sender_(std::move(sender)) {}

  template <typename... Args>
  explicit cancellable(Args&&... args) noexcept(
      std::is_nothrow_constructible_v<Sender, Args...>)
    : sender_(std::forward<Args>(args)...) {}

  // Rvalue and lvalue connect overloads. if-constexpr selects the
  // non-stop vs stoppable path within each.
  template <typename Receiver>
  friend auto tag_invoke(
      unifex::tag_t<connect>,
      cancellable&& self,
      Receiver&&
          receiver) noexcept(is_nothrow_connectable_v<Sender, Receiver>) {
    using nested_op_t = raw_connect_result_t<Sender, Receiver>;
    if constexpr (is_stop_never_possible_v<stop_token_type_t<Receiver>>) {
      return typename _op<nested_op_t>::non_stop_type{
          std::move(self.sender_), std::forward<Receiver>(receiver)};
    } else {
      static_assert(
          std::is_nothrow_invocable_v<
              decltype(&nested_op_t::stop),
              nested_op_t*>,
          "operation must provide a nothrow stop() method");
      using op_type = typename _op<
          nested_op_t>::template type<stop_token_type_t<Receiver>, StopsEarly>;
      return op_type{
          std::move(self.sender_),
          std::forward<Receiver>(receiver),
          get_stop_token(receiver)};
    }
  }

  template <typename Receiver>
  friend auto tag_invoke(
      unifex::tag_t<connect>,
      cancellable& self,
      Receiver&&
          receiver) noexcept(is_nothrow_connectable_v<Sender&, Receiver>) {
    using nested_op_t = raw_connect_result_t<Sender&, Receiver>;
    if constexpr (is_stop_never_possible_v<stop_token_type_t<Receiver>>) {
      return typename _op<nested_op_t>::non_stop_type{
          self.sender_, std::forward<Receiver>(receiver)};
    } else {
      static_assert(
          std::is_nothrow_invocable_v<
              decltype(&nested_op_t::stop),
              nested_op_t*>,
          "operation must provide a nothrow stop() method");
      using op_type = typename _op<
          nested_op_t>::template type<stop_token_type_t<Receiver>, StopsEarly>;
      return op_type{
          self.sender_,
          std::forward<Receiver>(receiver),
          get_stop_token(receiver)};
    }
  }

private:
  Sender sender_;
};

}  // namespace _cancellable

using _cancellable::cancellable;
using _cancellable::try_complete;

}  // namespace unifex

#include <unifex/detail/epilogue.hpp>
