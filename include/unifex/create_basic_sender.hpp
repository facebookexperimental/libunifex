/*
 * Copyright (c) Facebook, Inc. and its affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

#include <unifex/create_raw_sender.hpp>
#include <unifex/get_stop_token.hpp>
#include <unifex/manual_lifetime_union.hpp>

#include <unifex/detail/completion_forwarder.hpp>
#include <unifex/detail/prologue.hpp>

#include <mutex>

namespace unifex {

namespace _create_basic_sndr {

template <bool Valid, typename Factory, typename Arg>
struct _maybe_invoke_result;

template <typename Factory, typename Arg>
struct _maybe_invoke_result<true, Factory, Arg> {
  using type = std::invoke_result_t<Factory, Arg&>;
};

template <typename Factory>
struct _maybe_invoke_result<true, Factory, void> {
  using type = std::invoke_result_t<Factory>;
};

template <typename Factory, typename Arg>
struct _maybe_invoke_result<false, Factory, Arg> {
  using type = void;
};

template <typename Factory, typename Arg>
struct _factory_result {
  static constexpr bool valid = std::is_invocable_v<Factory, Arg&>;
  static constexpr bool nothrow = std::is_nothrow_invocable_v<Factory, Arg&>;
  using type = typename _maybe_invoke_result<valid, Factory, Arg>::type;
};

template <typename Factory>
struct _factory_result<Factory, void> {
  static constexpr bool valid = std::is_invocable_v<Factory>;
  static constexpr bool nothrow = std::is_nothrow_invocable_v<Factory>;
  using type = typename _maybe_invoke_result<valid, Factory, void>::type;
};

template <typename Factory, typename Arg, typename... Rest>
struct _first_valid_factory_result
  : public std::conditional_t<
        _factory_result<Factory, Arg>::valid,
        _factory_result<Factory, Arg>,
        _first_valid_factory_result<Factory, Rest...>> {
  static auto construct(Factory&& factory, Arg& arg, auto&... rest) noexcept(
      _factory_result<Factory, Arg>::valid
          ? _factory_result<Factory, Arg>::nothrow
          : _first_valid_factory_result<Factory, Rest...>::nothrow) {
    if constexpr (_factory_result<Factory, Arg>::valid) {
      return std::forward<Factory>(factory)(arg);
    } else {
      return _first_valid_factory_result<Factory, Rest...>::construct(
          std::forward<Factory>(factory), rest...);
    }
  }
};

template <typename Factory>
struct _first_valid_factory_result<Factory, void>
  : public _factory_result<Factory, void> {
  static auto construct(Factory&& factory) noexcept(
      _factory_result<Factory, void>::nothrow) {
    return std::forward<Factory>(factory)();
  }
};

template <typename Factory, typename... Args>
struct _valid_factory_result
  : _first_valid_factory_result<Factory, Args..., void> {
  static_assert(_valid_factory_result::valid, "Factory must be callable");
};

template <typename Factory, typename... Args>
using factory_result = typename _valid_factory_result<Factory, Args...>::type;

template <typename Factory, typename... Args>
constexpr bool nothrow_factory =
    _valid_factory_result<Factory, Args...>::nothrow;

template <typename Factory, typename... Args>
auto construct(Factory&& factory, Args&... args) noexcept(
    nothrow_factory<Factory, Args&...>) {
  return _valid_factory_result<Factory, Args&...>::construct(
      std::forward<Factory>(factory), args...);
}

struct _empty {
  struct factory {
    constexpr _empty operator()() const noexcept { return {}; }
  };
};

template <
    bool Forwarding,
    bool SendsDone,
    typename Receiver,
    typename... ValueTypes>
struct _receiver_wrapper;

template <typename Tr, typename Receiver, typename... ValueTypes>
using receiver_wrapper = _receiver_wrapper<
    Tr::is_always_scheduler_affine,
    Tr::sends_done,
    Receiver,
    ValueTypes...>;

template <typename Receiver, bool SendsDone, typename... ValueTypes>
struct _receiver_wrapper<false, SendsDone, Receiver, ValueTypes...> {
  explicit _receiver_wrapper(Receiver&& receiver) noexcept
    : receiver_(std::forward<Receiver>(receiver)) {}

  template <typename FwdFn>
  struct forwarding_state {
    template <typename FwdFactory>
    explicit forwarding_state(FwdFactory&& fwdFactory) : fwd_(fwdFactory()) {}

    static void
    deferred_complete(_receiver_wrapper* self, Receiver&& receiver) noexcept {
      std::move(self->state_.template get<forwarding_state>().fwd_)(
          std::forward<Receiver>(receiver));
    }

    FwdFn fwd_;
  };

  template <auto DeferFn, typename... Args>
  using forwarding_state_t =
      forwarding_state<decltype(DeferFn(UNIFEX_DECLVAL(Args)...)())>;

  ~_receiver_wrapper() noexcept { (*finalizer_)(this); }

  Receiver& get_receiver() noexcept { return receiver_; }

  void set_value(auto&&... ts) noexcept {
    UNIFEX_TRY {
      defer_complete_with(defer_set_value(
          static_cast<ValueTypes>(std::forward<decltype(ts)>(ts))...));
    }
    UNIFEX_CATCH(...) {
      defer_complete_with(defer_set_error(std::current_exception()));
    }
  }

  void set_error(std::exception_ptr ex) noexcept {
    defer_complete_with(defer_set_error(ex));
  }

  void set_done() noexcept
    requires SendsDone
  {
    defer_complete_with(defer_set_done());
  }

  static auto defer_set_value(ValueTypes&&... args) noexcept {
    return [&args...]() {
      return [... args{std::decay_t<ValueTypes>{std::move(args)}}](
                 Receiver&& receiver) mutable {
        unifex::set_value(std::forward<Receiver>(receiver), std::move(args)...);
      };
    };
  }

  static auto defer_set_error(std::exception_ptr ex) noexcept {
    return [ex{std::move(ex)}]() mutable noexcept {
      return [ex{std::move(ex)}](Receiver&& receiver) mutable noexcept {
        unifex::set_error(std::forward<Receiver>(receiver), std::move(ex));
      };
    };
  }

  static auto defer_set_done() noexcept {
    return []() noexcept {
      return [](Receiver&& receiver) noexcept {
        unifex::set_done(std::forward<Receiver>(receiver));
      };
    };
  }

  void defer_complete_with(auto&& deferred) noexcept(noexcept(deferred())) {
    using choice_t =
        forwarding_state<std::remove_cvref_t<decltype(deferred())>>;

    complete_ = &choice_t::deferred_complete;
    finalizer_ = [](_receiver_wrapper* self) noexcept {
      deactivate_union_member<choice_t>(self->state_);
    };
    activate_union_member_with<choice_t>(
        state_, [&deferred]() noexcept(noexcept(deferred())) {
          return choice_t{std::forward<decltype(deferred)>(deferred)};
        });
  }

  void complete() noexcept {
    UNIFEX_TRY {
      (*complete_)(this, std::move(this->receiver_));
    }
    UNIFEX_CATCH(...) {
      unifex::set_error(std::move(this->receiver_), std::current_exception());
    }
  }

  UNIFEX_NO_UNIQUE_ADDRESS Receiver receiver_;
  std::conditional_t<
      SendsDone,
      manual_lifetime_union<
          forwarding_state_t<defer_set_value, ValueTypes&&...>,
          forwarding_state_t<defer_set_error, std::exception_ptr>,
          forwarding_state_t<defer_set_done>>,
      manual_lifetime_union<
          forwarding_state_t<defer_set_value, ValueTypes&&...>,
          forwarding_state_t<defer_set_error, std::exception_ptr>>>
      state_;
  void (*complete_)(_receiver_wrapper*, Receiver&&) noexcept = nullptr;
  void (*finalizer_)(_receiver_wrapper* self) noexcept =
      [](_receiver_wrapper* /*self*/) noexcept {
      };
};

template <typename Receiver, bool SendsDone, typename... ValueTypes>
struct _receiver_wrapper<true, SendsDone, Receiver, ValueTypes...>
  : public _receiver_wrapper<false, SendsDone, Receiver, ValueTypes...> {
  using _receiver_wrapper<false, SendsDone, Receiver, ValueTypes...>::
      _receiver_wrapper;

  void forward_set_value() noexcept {
    _receiver_wrapper<false, SendsDone, Receiver, ValueTypes...>::complete();
  }

  void complete() noexcept { fwd_.start(*this); }

  completion_forwarder<_receiver_wrapper, Receiver> fwd_;
};

enum class _event_type : uint8_t { start, callback, errback, stop };

template <_event_type Type>
struct _event {
  static constexpr bool is_start{Type == _event_type::start};
  static constexpr bool is_callback{Type == _event_type::callback};
  static constexpr bool is_errback{Type == _event_type::errback};
  static constexpr bool is_stop{Type == _event_type::stop};
};

struct _unsafe_cb_base {
  struct ptr {
    template <typename Op>
    Op* op() const noexcept {
      return reinterpret_cast<Op*>(ptr_);
    }

    operator bool() const noexcept { return ptr_ != nullptr; }

    void* ptr_;
  };

  template <typename Op>
  explicit _unsafe_cb_base(Op& op) noexcept : op_(&op) {}

  ptr get() const noexcept { return ptr{op_}; }

  void* opaque() const noexcept { return op_; }

  static ptr from_opaque(void* o) noexcept {
    UNIFEX_ASSERT(o != nullptr);
    return ptr{o};
  }

  void* op_{nullptr};
};

struct _safe_cb_base {
  // Strong references are held by the operation until it finishes and by each
  // safe callback while it executes; releasing the last one completes the
  // operation (see _op::_completer).
  using holder = std::shared_ptr<void*>;

  struct ptr {
    template <typename Op>
    Op* op() const noexcept {
      return static_cast<Op*>(*ptr_);
    }

    operator bool() const noexcept { return ptr_ != nullptr; }

    holder ptr_;
  };

  explicit _safe_cb_base(const holder& holder) noexcept : weak_(holder) {}

  ptr get() const noexcept { return ptr{weak_.lock()}; }

  void* opaque() noexcept { return this; }

  static _safe_cb_base& from_opaque(void* o) noexcept {
    UNIFEX_ASSERT(o != nullptr);
    return *reinterpret_cast<_safe_cb_base*>(o);
  }

  std::weak_ptr<void*> weak_;
};

struct _do_nothing {};

template <typename Fallback, typename... Args>
class _opaque_safe_cb : private _safe_cb_base {
public:
  auto callback() const& noexcept { return callback_; }

  void* context() & noexcept { return opaque(); }

private:
  template <
      typename Op,
      typename Base,
      typename Event,
      typename F,
      typename... A>
  friend class _callback;

  using fallback_t = Fallback;

  explicit _opaque_safe_cb(
      const _safe_cb_base& base,
      Fallback&& fallback,
      void (*cb)(void*, Args...)) noexcept
    : _safe_cb_base(base)
    , callback_(cb)
    , fallback_(std::forward<Fallback>(fallback)) {}

  template <typename Op, typename Event>
  static void callback(void* o, Args... args);

  void (*callback_)(void*, Args...);
  UNIFEX_NO_UNIQUE_ADDRESS mutable Fallback fallback_;
};

template <typename Fallback, typename... Args>
template <typename Op, typename Event>
void _opaque_safe_cb<Fallback, Args...>::callback(void* o, Args... args) {
  static constexpr bool nothrow_body{noexcept(
      UNIFEX_DECLVAL(Op).body(UNIFEX_DECLVAL(Event), UNIFEX_DECLVAL(Args)...))};

  auto& self{static_cast<_opaque_safe_cb&>(from_opaque(o))};

  if (auto ptr = self.get(); ptr &&
      ptr.template op<Op>()->template callback_impl<nothrow_body, Event>(
          std::forward<Args>(args)...)) {
    return;
  }

  // As in _callback::operator(), the fallback runs without holding a strong
  // reference so that it cannot delay completion of the operation.
  if constexpr (std::is_pointer_v<Fallback>) {
    (*self.fallback_)(std::forward<Args>(args)...);
  } else if constexpr (!std::is_same_v<Fallback, _do_nothing>) {
    std::move(self.fallback_)(std::forward<Args>(args)...);
  }
}

template <
    typename Op,
    typename Base,
    typename Event,
    typename Fallback,
    typename... Args>
class _callback : private Base {
  static constexpr bool nothrow_body{noexcept(
      UNIFEX_DECLVAL(Op).body(UNIFEX_DECLVAL(Event), UNIFEX_DECLVAL(Args)...))};

public:
  explicit _callback(auto& ref, Fallback&& fallback) noexcept
    : Base(ref)
    , fallback_(std::forward<Fallback>(fallback)) {}

  void operator()(Args... args) const noexcept {
    // For safe callbacks, ptr holds a strong reference that keeps the
    // operation from completing (and being destroyed) until callback_impl()
    // has released the lock; it is released before the fallback runs.
    if (auto ptr = this->get()) {
      if (ptr.template op<Op>()->template callback_impl<nothrow_body, Event>(
              std::forward<Args>(args)...)) {
        return;
      }
    }

    if constexpr (!std::is_same_v<Fallback, _do_nothing>) {
      std::move(fallback_)(std::forward<Args>(args)...);
    }
  }

  std::pair<void*, void (*)(void*, Args...)> opaque() const noexcept
    requires std::is_same_v<Base, _unsafe_cb_base>
  {
    return {
        Base::opaque(), [](void* o, Args... args) {
          if (auto ptr = Base::from_opaque(o)) {
            ptr.template op<Op>()->template callback_impl<nothrow_body, Event>(
                std::forward<Args>(args)...);
          }
        }};
  }

  template <typename OpaqueCb = _opaque_safe_cb<Fallback, Args...>>
  auto opaque() const& noexcept
    requires std::is_same_v<Base, _safe_cb_base>
  {
    return OpaqueCb{
        *this,
        typename OpaqueCb::fallback_t{fallback_},
        &OpaqueCb::template callback<Op, Event>};
  }

  template <typename OpaqueCb = _opaque_safe_cb<Fallback, Args...>>
  auto opaque() && noexcept
    requires std::is_same_v<Base, _safe_cb_base>
  {
    return OpaqueCb{
        std::move(*this),
        typename OpaqueCb::fallback_t{std::move(fallback_)},
        &OpaqueCb::template callback<Op, Event>};
  }

private:
  UNIFEX_NO_UNIQUE_ADDRESS mutable Fallback fallback_;
};

struct _state {
  enum phase : uint8_t { starting, started, stopped_early, completed_normally };

  template <typename... ArgRefs>
  struct guard {
    using guard_t = decltype(construct(UNIFEX_DECLVAL(ArgRefs)...));

    guard(_state& state, ArgRefs... args) noexcept
      : guard_(construct(args...))
      , recursion_(state.recursion_) {
      ++recursion_;
    }

    ~guard() noexcept { --recursion_; }

    guard_t guard_;
    uint16_t& recursion_;
  };

  bool finished() const noexcept {
    return phase_ == stopped_early || phase_ == completed_normally;
  }

  bool completed() const noexcept { return finished() && recursion_ == 1; }

  bool not_started() const noexcept { return phase_ == starting; }

  void set_started() noexcept {
    switch (phase_) {
      case starting: phase_ = started; break;
      case stopped_early: break;
      default: std::terminate();
    }
  }

  void set_finished() noexcept {
    switch (phase_) {
      case starting: phase_ = stopped_early; break;
      case started: phase_ = completed_normally; break;
      default: std::terminate();
    }
  }

  auto lock(auto&... args) noexcept {
    return guard<decltype(args)...>{*this, args...};
  }

  uint16_t recursion_{0};
  phase phase_{starting};
};

struct _lockable {
  struct factory {
    auto operator()(_lockable& state) const noexcept {
      return std::lock_guard{state.mutex_};
    }
  };

  std::recursive_mutex mutex_;
};

struct _lockable_state
  : public _state
  , public _lockable {};

template <typename Op>
struct _stop_callback {
  void operator()() const noexcept {
    _safe_cb_base::holder holder;
    bool completed{false};

    {
      auto guard{op_.lock()};
      if (op_.state_.finished()) {
        // Can safely ignore stop request after sender has completed
        return;
      }

      if (op_.state_.not_started()) {
        op_.set_done();
        return;  // op_.start_impl() will complete the operation
      }

      op_.template invoke_body<Op::nothrow_on_stop()>(
          _event<_event_type::stop>{});
      completed = op_.claim_completion(holder);
    }

    if (completed) {
      op_.complete_after_callbacks(std::move(holder));
    }
  }

  Op& op_;
};

template <
    typename Tr,
    typename Receiver,
    typename Body,
    typename CtxFactory,
    typename LockFactory,
    typename... ValueTypes>
class _op {
  using receiver_wrapper_t = receiver_wrapper<Tr, Receiver, ValueTypes...>;
  using context_t = factory_result<CtxFactory, Receiver&>;
  using state_t = std::conditional_t<
      std::is_same_v<LockFactory, _lockable::factory>,
      _lockable_state,
      _state>;
  using stop_callback_t = std::conditional_t<
      Tr::sends_done,
      manual_lifetime<typename stop_token_type_t<
          Receiver>::template callback_type<_stop_callback<_op>>>,
      _empty>;

  static_assert(
      nothrow_factory<LockFactory, context_t&, _lockable_state&>,
      "Lock factory must be noexcept");

  template <
      typename Op,
      typename Base,
      typename Event,
      typename Fallback,
      typename... Args>
  friend class _callback;

  template <typename Fallback, typename... Args>
  friend class _opaque_safe_cb;

  template <typename Op>
  friend struct _stop_callback;

public:
  _op(Receiver&& receiver, CtxFactory&& ctx_factory, LockFactory&& lock_factory, Body&& body) noexcept(
      std::is_nothrow_constructible_v<receiver_wrapper_t, Receiver> &&
      nothrow_factory<CtxFactory, Receiver&> &&
      std::is_nothrow_constructible_v<LockFactory, LockFactory&&> &&
      std::is_nothrow_constructible_v<Body, Body&&>)
    : receiver_(std::forward<Receiver>(receiver))
    , ctx_(construct(
          std::forward<CtxFactory>(ctx_factory), receiver_.get_receiver()))
    , lock_factory_(std::forward<LockFactory>(lock_factory))
    , body_(std::forward<Body>(body)) {}

  ~_op() noexcept {
    if (safe_cb_holder_ != nullptr) {
      // Destroyed before completion (a bug in user code): releasing the last
      // reference must not complete the destroyed operation.
      *safe_cb_holder_ = nullptr;
    }

    if constexpr (Tr::sends_done) {
      if (state_.phase_ == _state::started) {
        // Should not happen, but possible due to bugs in user code
        stop_.destruct();
      }
    }
  }

  context_t& context() noexcept
    requires(!std::is_same_v<context_t, _empty>)
  {
    return ctx_;
  }

  template <typename... Ts>
    requires(convertible_to<Ts, ValueTypes> && ...)
  void set_value(Ts&&... args) noexcept {
    if (!state_.finished()) {
      state_.set_finished();
      receiver_.set_value(std::forward<decltype(args)>(args)...);
    }
  }

  void set_error(std::exception_ptr ex) noexcept {
    if (!state_.finished()) {
      state_.set_finished();
      receiver_.set_error(ex);
    }
  }

  template <typename Ex>
  void set_error(Ex&& ex) noexcept {
    set_error(std::make_exception_ptr(std::forward<Ex>(ex)));
  }

  void set_done() noexcept
    requires Tr::sends_done
  {
    if (!state_.finished()) {
      state_.set_finished();
      receiver_.set_done();
    }
  }

  template <typename... Args>
  friend auto unsafe_callback(_op& op) noexcept {
    using Event = _event<_event_type::callback>;
    return _callback<_op, _unsafe_cb_base, Event, _do_nothing, Args...>{op, {}};
  }

  template <typename... Args>
  friend auto unsafe_errback(_op& op) noexcept {
    using Event = _event<_event_type::errback>;
    return _callback<_op, _unsafe_cb_base, Event, _do_nothing, Args...>{op, {}};
  }

  template <typename... Args>
  friend auto safe_callback(_op& op) noexcept {
    using Event = _event<_event_type::callback>;
    return _callback<_op, _safe_cb_base, Event, _do_nothing, Args...>{
        op.safe_cb_holder(), {}};
  }

  template <typename... Args>
  friend auto safe_callback(_op& op, auto&& fallback) noexcept
    requires std::is_invocable_v<decltype(fallback), Args...>
  {
    using Fallback = std::decay_t<decltype(fallback)>;
    using Event = _event<_event_type::callback>;
    return _callback<_op, _safe_cb_base, Event, Fallback, Args...>{
        op.safe_cb_holder(), std::forward<Fallback>(fallback)};
  }

  template <typename... Args>
  friend auto safe_errback(_op& op) noexcept {
    using Event = _event<_event_type::errback>;
    return _callback<_op, _safe_cb_base, Event, _do_nothing, Args...>{
        op.safe_cb_holder(), {}};
  }

  template <typename... Args>
  friend auto safe_errback(_op& op, auto&& fallback) noexcept
    requires std::is_invocable_v<decltype(fallback), Args...>
  {
    using Fallback = std::decay_t<decltype(fallback)>;
    using Event = _event<_event_type::errback>;
    return _callback<_op, _safe_cb_base, Event, Fallback, Args...>{
        op.safe_cb_holder(), std::forward<Fallback>(fallback)};
  }

private:
  template <typename Event, typename... Args>
    requires std::is_invocable_v<Body, Event, _op&, Args...>
  void body(Event evt, Args&&... args) noexcept(
      noexcept(this->body_(evt, *this, std::forward<Args>(args)...))) {
    body_(evt, *this, std::forward<Args>(args)...);
  }

  void body(_event<_event_type::start> /* evt */) noexcept(
      noexcept(this->body_.start(*this)))
    requires requires(_op& self, Body& body) { body.start(self); }
  {
    body_.start(*this);
  }

  template <typename... Args>
    requires requires(_op& self, Body& body, Args&&... args) {
      body.callback(self, std::forward<Args>(args)...);
    }
  void body(_event<_event_type::callback> /* evt */, Args&&... args) noexcept(
      noexcept(this->body_.callback(*this, std::forward<Args>(args)...))) {
    body_.callback(*this, std::forward<Args>(args)...);
  }

  template <typename... Args>
    requires requires(_op& self, Body& body, Args&&... args) {
      body.errback(self, std::forward<Args>(args)...);
    }
  void body(_event<_event_type::errback> /* evt */, Args&&... args) noexcept(
      noexcept(this->body_.errback(*this, std::forward<Args>(args)...))) {
    body_.errback(*this, std::forward<Args>(args)...);
  }

  void body(_event<_event_type::stop> /* evt */) noexcept(
      noexcept(this->body_.stop(*this)))
    requires requires(_op& self, Body& body) { body.stop(self); }
  {
    body_.stop(*this);
  }

  static constexpr bool nothrow_on_start() noexcept {
    return noexcept(UNIFEX_DECLVAL(_op).body(_event<_event_type::start>{}));
  }

  static constexpr bool nothrow_on_stop() noexcept {
    return !Tr::sends_done ||
        noexcept(UNIFEX_DECLVAL(_op).body(_event<_event_type::stop>{}));
  }

  friend void tag_invoke(tag_t<start>, _op& self) noexcept {
    self.start_impl();
  }

  auto lock() noexcept { return state_.lock(lock_factory_, ctx_, state_); }

  void start_impl() noexcept {
    if constexpr (Tr::sends_done) {
      stop_.construct(
          get_stop_token(receiver_.get_receiver()), _stop_callback<_op>{*this});
    }

    _safe_cb_base::holder holder;
    bool completed{false};

    {
      auto guard{lock()};
      state_.set_started();

      if (!state_.finished()) {
        // Did not stop before start
        invoke_body<nothrow_on_start()>(_event<_event_type::start>{});
      }

      completed = claim_completion(holder);
    }

    if (completed) {
      complete_after_callbacks(std::move(holder));
    }
  }

  template <bool Noexcept, typename Event, typename... Args>
  bool callback_impl(Args&&... args) noexcept {
    _safe_cb_base::holder holder;
    bool completed{false};

    {
      auto guard{lock()};
      if (state_.finished()) {
        return false;
      }

      invoke_body<Noexcept>(Event{}, std::forward<Args>(args)...);
      completed = claim_completion(holder);
    }

    if (completed) {
      complete_after_callbacks(std::move(holder));
    }

    return true;
  }

  // Must be called under the lock: an exception escaping the body completes
  // the operation with an error in the same critical section, so that no
  // other event can observe it unfinished in between.
  template <bool Noexcept, typename Event, typename... Args>
  void invoke_body(Event evt, Args&&... args) noexcept {
    if constexpr (Noexcept) {
      body(evt, std::forward<Args>(args)...);
    } else {
      UNIFEX_TRY {
        body(evt, std::forward<Args>(args)...);
      }
      UNIFEX_CATCH(...) {
        set_error(std::current_exception());
      }
    }
  }

  // Must be called under the lock. Returns true exactly once: in the outermost
  // critical section that observes the operation finished. The operation's own
  // reference to the safe callback holder is then moved into `holder` and the
  // caller must pass it to complete_after_callbacks() after unlocking.
  bool claim_completion(_safe_cb_base::holder& holder) noexcept {
    if (!state_.completed()) {
      return false;
    }
    holder = std::move(safe_cb_holder_);
    return true;
  }

  // Must be called without the lock. Safe callbacks still executing on other
  // threads (possibly waiting for the lock) hold their own references: the
  // operation is completed by whichever thread releases the last one, here or
  // in a callback as soon as it leaves the lock.
  void complete_after_callbacks(_safe_cb_base::holder&& holder) noexcept {
    if (holder == nullptr) {
      complete();
    } else {
      holder.reset();
    }
  }

  void complete() noexcept {
    if constexpr (Tr::sends_done) {
      stop_.destruct();
    }
    receiver_.complete();
  }

  // Owned by the shared state of the safe callback holder; completes the
  // operation when the last strong reference is released.
  struct _completer {
    explicit _completer(_op* op) noexcept : op_(op) {}

    _completer(_completer&&) = delete;

    ~_completer() {
      if (op_ != nullptr) {
        static_cast<_op*>(op_)->complete();
      }
    }

    void* op_;
  };

  const _safe_cb_base::holder& safe_cb_holder() noexcept {
    if (safe_cb_holder_ == nullptr) {
      auto completer{std::make_shared<_completer>(this)};
      safe_cb_holder_ = _safe_cb_base::holder{completer, &completer->op_};
    }
    return safe_cb_holder_;
  }

  state_t state_;
  // Points at _completer::op_. Released at the point of completion (see
  // claim_completion()), so that safe callbacks arriving afterwards fail to
  // lock their weak_ptr and never touch the (possibly destroyed) operation.
  _safe_cb_base::holder safe_cb_holder_{nullptr};

  UNIFEX_NO_UNIQUE_ADDRESS receiver_wrapper_t receiver_;
  UNIFEX_NO_UNIQUE_ADDRESS stop_callback_t stop_;
  UNIFEX_NO_UNIQUE_ADDRESS context_t ctx_;
  UNIFEX_NO_UNIQUE_ADDRESS LockFactory lock_factory_;
  UNIFEX_NO_UNIQUE_ADDRESS Body body_;
};

template <typename... ValueTypes>
class _fn {
public:
  template <
      typename Body,
      typename Tr =
          decltype(with_sender_traits<_make_traits::sender_traits_literal{}>)>
    requires move_constructible<Body> && _make_traits::is_traits_type_v<Tr>
  auto operator()(Body && body, Tr = {}) const
      noexcept(std::is_nothrow_constructible_v<Body, Body&&>) {
    return create_sender(
        std::forward<Body>(body),
        _empty::factory{},
        _lockable::factory{},
        Tr{});
  }

  template <
      typename Body,
      typename CtxFactory,
      typename Tr =
          decltype(with_sender_traits<_make_traits::sender_traits_literal{}>)>
    requires move_constructible<Body> && move_constructible<CtxFactory> &&
      (!_make_traits::is_traits_type_v<std::decay_t<CtxFactory>>) &&
      _make_traits::is_traits_type_v<Tr>
  auto operator()(Body && body, CtxFactory && ctxFactory, Tr = {}) const
      noexcept(
          std::is_nothrow_constructible_v<Body, Body&&> &&
          std::is_nothrow_constructible_v<CtxFactory, CtxFactory&&>) {
    return create_sender(
        std::forward<Body>(body),
        std::forward<CtxFactory>(ctxFactory),
        _lockable::factory{},
        Tr{});
  }

  template <
      typename Body,
      typename CtxFactory,
      typename LockFactory,
      typename Tr =
          decltype(with_sender_traits<_make_traits::sender_traits_literal{}>)>
    requires move_constructible<Body> && move_constructible<CtxFactory> &&
      move_constructible<LockFactory> &&
      (!_make_traits::is_traits_type_v<std::decay_t<LockFactory>>) &&
      _make_traits::is_traits_type_v<Tr>
  auto operator()(
      Body && body,
      CtxFactory &&
          ctxFactory, LockFactory && lockFactory, Tr = {}) const
      noexcept(
          std::is_nothrow_constructible_v<Body, Body&&> &&
          std::is_nothrow_constructible_v<CtxFactory, CtxFactory&&> &&
          std::is_nothrow_constructible_v<LockFactory, LockFactory&&>) {
    return create_sender(
        std::forward<Body>(body),
        std::forward<CtxFactory>(ctxFactory),
        std::forward<LockFactory>(lockFactory),
        Tr{});
  }

private:
  template <
      typename Body,
      typename CtxFactory,
      typename LockFactory,
      typename Tr>
  static auto
  create_sender(Body&& body, CtxFactory&& ctxFactory, LockFactory&& lockFactory, Tr) noexcept(
      std::is_nothrow_constructible_v<Body, Body&&> &&
      std::is_nothrow_constructible_v<CtxFactory, CtxFactory&&> &&
      std::is_nothrow_constructible_v<LockFactory, LockFactory&&>) {
    return create_raw_sender<ValueTypes...>(
        [body{std::forward<Body>(body)},
         ctxFactory{std::forward<CtxFactory>(ctxFactory)},
         lockFactory{std::forward<LockFactory>(lockFactory)}](
            auto&& receiver) mutable noexcept(std::
                                                  is_nothrow_constructible_v<
                                                      _op<Tr,
                                                          decltype(receiver),
                                                          Body,
                                                          CtxFactory,
                                                          LockFactory,
                                                          ValueTypes...>>) {
          return _op<
              Tr,
              std::decay_t<decltype(receiver)>,
              Body,
              CtxFactory,
              LockFactory,
              ValueTypes...>{
              std::forward<decltype(receiver)>(receiver),
              std::move(ctxFactory),
              std::move(lockFactory),
              std::move(body)};
        },
        Tr{});
  }
};
}  // namespace _create_basic_sndr

template <typename... ValueTypes>
inline constexpr _create_basic_sndr::_fn<ValueTypes...> create_basic_sender{};

template <typename... Args>
using basic_sender_opaque_callback = _create_basic_sndr::
    _opaque_safe_cb<_create_basic_sndr::_do_nothing, Args...>;

template <typename Fallback, typename... Args>
using basic_sender_opaque_callback_with_fallback =
    _create_basic_sndr::_opaque_safe_cb<Fallback, Args...>;

}  // namespace unifex

#include <unifex/detail/epilogue.hpp>
