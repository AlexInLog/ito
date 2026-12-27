#pragma once

#include <ito/coro.hpp>
#include <ito/details/ready_node.hpp>
#include <ito/details/utils/finally.hpp>
#include <ito/details/utils/intrusive_queue.hpp>
#include <ito/details/utils/raii_coroutine_handle.hpp>
#include <ito/exceptions.hpp>
#include <ito/fwd.hpp>
#include <ito/task.hpp>

#include <array>
#include <chrono>
#include <concepts>
#include <coroutine>
#include <cstddef>
#include <memory>
#include <new>
#include <optional>
#include <thread>
#include <type_traits>
#include <utility>

namespace ito::details
{
    // Nobody awaits a callback, so an exception would unwind an unrelated run_until_complete().
    template<typename Fn>
    concept loop_callback = std::is_nothrow_invocable_v<std::decay_t<Fn>&> && std::constructible_from<std::decay_t<Fn>, Fn&&>;

    template<typename Fn>
    class posted_callback final : public intrusive_ready_node
    {
    public:
        template<typename F>
            requires (!std::same_as<std::remove_cvref_t<F>, posted_callback>)
        explicit posted_callback(F&& callback)
            : intrusive_ready_node{g_S_OPS}
            , m_callback(std::forward<F>(callback))
        {
        }

    private:
        static auto take_ownership(intrusive_ready_node& node) noexcept
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
            return std::unique_ptr<posted_callback>{&static_cast<posted_callback&>(node)};
        }

        static void invoke(intrusive_ready_node& node, std::optional<std::chrono::steady_clock::time_point>) noexcept
        {
            const auto owner = take_ownership(node);
            owner->m_callback();
        }

        static void discard(intrusive_ready_node& node) noexcept { static_cast<void>(take_ownership(node)); }

        static constexpr ops g_S_OPS{.invoke = &invoke, .discard = &discard};

        Fn m_callback;
    };

    // One pending sleep. It lives in the sleep's awaitable, in the sleeping frame, and points at that frame's promise:
    // a frame destroys the awaitable, unlinking the timer, before its promise, so the pointer never dangles. Cancelling
    // a sleep is just destroying its frame.
    struct timer_node final : public utils::intrusive_queue_node
    {
        explicit timer_node(std::chrono::steady_clock::time_point deadline) noexcept
            : deadline{deadline}
        {
        }

        static bool earlier(const timer_node& a, const timer_node& b) noexcept { return a.deadline < b.deadline; }

        std::chrono::steady_clock::time_point deadline;
        // the sleeping frame's promise, queued once the deadline passes; set when the frame suspends
        auto_discard_ready_node_ptr frame{};
    };

    struct loop_internals;
} // namespace ito::details

namespace ito
{
    struct type_erased_t
    {
    };

    inline constexpr type_erased_t type_erased{}; // NOLINT(readability-identifier-naming)

    // The callback's concrete type is stored inline. Resetting the payload before invoking it allows
    // the callback to destroy its own handle. Destroying a pending handle cancels the callback.
    template<typename Fn = void>
    class [[nodiscard("destroying a scheduled_callback cancels it")]] scheduled_callback final : private details::intrusive_ready_node
    {
        friend class loop;

        template<typename F>
        scheduled_callback(details::utils::intrusive_queue<details::intrusive_ready_node>& queue, F&& callback)
            : details::intrusive_ready_node{g_S_OPS}
            , m_callback(std::in_place, std::forward<F>(callback))
        {
            queue.push_back(*this);
        }

    public:
        scheduled_callback(scheduled_callback&& other) noexcept
            : details::intrusive_ready_node{std::move(static_cast<details::intrusive_ready_node&>(other))}
            , m_callback{std::move(other.m_callback)}
        {
            other.m_callback.reset();
        }

        scheduled_callback(const scheduled_callback&)            = delete;
        scheduled_callback& operator=(const scheduled_callback&) = delete;
        scheduled_callback& operator=(scheduled_callback&&)      = delete;
        ~scheduled_callback() noexcept                           = default;

    private:
        static void invoke(details::intrusive_ready_node& node, std::optional<std::chrono::steady_clock::time_point>) noexcept
        {
            auto& self = static_cast<scheduled_callback&>(node); // NOLINT(cppcoreguidelines-pro-type-static-cast-downcast)
            // Only a queued handle reaches invoke(), and its payload is still engaged.
            Fn callback(std::move(*self.m_callback)); // NOLINT(bugprone-unchecked-optional-access)
            self.m_callback.reset();
            callback();
        }

        static constexpr ops g_S_OPS{.invoke = &invoke};

        mutable std::optional<Fn> m_callback;
    };

    // A type-erased callback. Small nothrow-movable callables are stored inline, others on the heap.
    // Destroying the handle cancels the callback if it hasn't run yet; moving it keeps its place in the queue.
    // The handle may outlive the loop, which unlinks it on destruction.
    template<>
    class [[nodiscard("destroying a scheduled_callback cancels it")]] scheduled_callback<void> final : private details::intrusive_ready_node
    {
        struct alignas(void*) storage
        {
            std::array<std::byte, 2 * sizeof(void*)> bytes{};
        };

        struct callback_ops : ops
        {
            // Transfers the payload to dst when present and always destroys the source payload.
            void (*manage)(storage& src, storage* dst) noexcept {};
        };

        template<typename F>
        static constexpr bool g_FITS_INLINE =
            sizeof(F) <= sizeof(storage) && alignof(F) <= alignof(storage) && std::is_nothrow_move_constructible_v<F>;

        template<typename F>
        struct heap_stored
        {
            template<typename U>
                requires (!std::same_as<std::remove_cvref_t<U>, heap_stored>)
            explicit heap_stored(U&& f)
                : ptr{std::make_unique<F>(std::forward<U>(f))}
            {
            }

            void operator()() noexcept { (*ptr)(); }

            std::unique_ptr<F> ptr;
        };

        template<typename F>
        using stored_t = std::conditional_t<g_FITS_INLINE<F>, F, heap_stored<F>>;

        template<typename Stored>
        static Stored* payload_address(storage& s) noexcept
        {
            return reinterpret_cast<Stored*>(s.bytes.data()); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
        }

        template<typename Stored>
        static void invoke(details::intrusive_ready_node& node, std::optional<std::chrono::steady_clock::time_point>) noexcept
        {
            auto& self   = static_cast<scheduled_callback&>(node); // NOLINT(cppcoreguidelines-pro-type-static-cast-downcast)
            auto* stored = std::launder(payload_address<Stored>(self.m_storage));
            self.m_ops   = nullptr;

            // The callable may destroy its own handle. Its captures belong to this local during invocation.
            Stored callback(std::move(*stored));
            std::destroy_at(stored);
            callback();
        }

        template<typename Stored>
        static void manage(storage& src, storage* dst) noexcept
        {
            auto* stored = std::launder(payload_address<Stored>(src));
            if (dst)
                std::construct_at(payload_address<Stored>(*dst), std::move(*stored));
            std::destroy_at(stored);
        }

        template<typename Stored>
        static constexpr callback_ops g_S_OPS{ops{.invoke = &invoke<Stored>}, &manage<Stored>};

        template<typename Fn>
        scheduled_callback(details::utils::intrusive_queue<details::intrusive_ready_node>& queue, Fn&& callback)
            : details::intrusive_ready_node{g_S_OPS<stored_t<std::decay_t<Fn>>>}
        {
            using stored_type = stored_t<std::decay_t<Fn>>;
            static_assert(g_FITS_INLINE<stored_type>, "the heap fallback must itself fit inline");
            std::construct_at(payload_address<stored_type>(m_storage), std::forward<Fn>(callback));
            queue.push_back(*this);
        }

    public:
        friend class loop;

        scheduled_callback(scheduled_callback&& other) noexcept
            : details::intrusive_ready_node{std::move(static_cast<details::intrusive_ready_node&>(other))}
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
            if (const auto* table = static_cast<const callback_ops*>(std::exchange(other.m_ops, nullptr)))
                table->manage(other.m_storage, &m_storage);
        }

        ~scheduled_callback() noexcept
        {
            // NOLINTNEXTLINE(cppcoreguidelines-pro-type-static-cast-downcast)
            if (const auto* table = static_cast<const callback_ops*>(m_ops))
                table->manage(m_storage, nullptr);
        }

        scheduled_callback(const scheduled_callback&)            = delete;
        scheduled_callback& operator=(const scheduled_callback&) = delete;
        scheduled_callback& operator=(scheduled_callback&&)      = delete;

    private:
        // run() moves the payload out even from a const handle.
        mutable storage m_storage{};
    };

    class loop
    {
        friend struct details::loop_internals;

        [[noreturn]] static inline void throw_loop_already_running()
        {
            throw exceptions::invalid_loop_state{"loop::run_until_complete() called from within an already-running loop on this thread"};
        }

        [[noreturn]] static inline void throw_no_active_loop()
        {
            throw exceptions::invalid_loop_state{"no loop is currently running on this thread"};
        }

        auto lock()
        {
            auto& current_loop_ptr = current_impl();
            if (!current_loop_ptr) [[likely]]
            {
                current_loop_ptr = this;
                return details::utils::finally{[]() noexcept { current_impl() = nullptr; }};
            }
            throw_loop_already_running();
        }

        static loop*& current_impl()
        {
            static thread_local loop* s_loop{};
            return s_loop;
        }

    public:
        class sleep_awaitable
        {
        public:
            explicit sleep_awaitable(std::chrono::steady_clock::time_point deadline) noexcept
                : m_deadline(deadline)
            {
            }

            // A named member rather than a class local to operator co_await(): a local class can't have the member
            // template await_suspend() needs. Returned as a prvalue, so it's never moved once its timer is linked.
            class awaitable
            {
            public:
                explicit awaitable(std::chrono::steady_clock::time_point deadline) noexcept
                    : m_timer{deadline}
                {
                }

                [[nodiscard]] bool await_ready() const noexcept { return std::chrono::steady_clock::now() >= m_timer.deadline; }

                // Typed handle: the timer queues the sleeping frame's own node, which only ito coroutines have.
                template<std::derived_from<details::base_promise_type> Promise>
                void await_suspend(std::coroutine_handle<Promise> h)
                {
                    auto& l = loop::current(); // throws before anything is linked
                    m_timer.frame.set(&h.promise());
                    l.m_timers.push_back_sorted(m_timer, details::timer_node::earlier);
                }

                static constexpr void await_resume() noexcept { }

            private:
                details::timer_node m_timer;
            };

            auto operator co_await() const noexcept { return awaitable{m_deadline}; }

        private:
            std::chrono::steady_clock::time_point m_deadline;
        };

    public:
        loop() = default;

        loop(loop&&) noexcept        = default;
        loop(const loop&)            = delete;
        loop& operator=(loop&&)      = delete;
        loop& operator=(const loop&) = delete;

        ~loop() noexcept
        {
            while (!m_queue.empty()) m_queue.pop_front().discard();
        }

        template<typename T>
        T run_until_complete(ito::coro<T>&& coro)
        {
            [[maybe_unused]] const auto locked = lock();

            details::utils::raii_coroutine_handle<typename ito::coro<T>::promise_type> h = std::move(coro).detach();
            run_until_complete_impl(h.template get<void>(), h.promise());
            return h->get_result();
        }

        template<typename T>
        ito::task<T> create_task(ito::coro<T>&& coro)
        {
            auto h = std::move(coro).detach();
            m_queue.push_back(h.promise());
            return ito::task<T>{static_cast<details::utils::raii_coroutine_handle<>>(std::move(h))};
        }

        // Queues a callback for a later tick, storing its concrete type inline in the returned handle. The
        // callable must be nothrow-movable. Destroying the handle before invocation cancels the callback.
        // Captured references must remain valid while the callback is pending and during invocation.
        template<typename Fn>
            requires details::loop_callback<Fn> && std::is_nothrow_move_constructible_v<std::decay_t<Fn>>
        scheduled_callback<std::decay_t<Fn>> schedule(Fn&& callback)
        {
            return scheduled_callback<std::decay_t<Fn>>{m_queue, std::forward<Fn>(callback)};
        }

        // Explicit type erasure for handles that need a common type. A callable may require heap storage.
        template<typename Fn>
            requires details::loop_callback<Fn>
        scheduled_callback<> schedule(Fn&& callback, type_erased_t)
        {
            return scheduled_callback<>{m_queue, std::forward<Fn>(callback)};
        }

        // Allocates a loop-owned callback for a later tick. Prefer schedule() when a caller can keep the
        // cancellation handle. The loop releases a posted callback after invocation or during teardown.
        // Captured references must remain valid for the callback's lifetime.
        template<typename Fn>
            requires details::loop_callback<Fn>
        void post(Fn&& callback)
        {
            auto node = std::make_unique<details::posted_callback<std::decay_t<Fn>>>(std::forward<Fn>(callback));
            m_queue.push_back(*node);
            static_cast<void>(node.release());
        }

        // Allocates a loop-owned task for a later tick. Prefer create_task() when a caller can keep the
        // cancellation handle. The loop releases a posted task after task is done, retired or during teardown.
        // Captured references must remain valid for the coro's lifetime.
        template<typename T>
        void spawn(ito::coro<T>&& coro)
        {
            ito::details::utils::raii_coroutine_handle<typename ito::coro<T>::promise_type> h = std::move(coro).detach();

            auto& p    = std::move(h).detach().promise();
            p.detached = true;
            m_queue.push_back(p);
        }

        [[nodiscard]] static auto sleep_until(std::chrono::steady_clock::time_point deadline) { return sleep_awaitable{deadline}; }

        template<typename Rep, typename Period>
        [[nodiscard]] static auto sleep_for(std::chrono::duration<Rep, Period> duration)
        {
            return sleep_until(std::chrono::steady_clock::now() + duration);
        }

        static loop& current()
        {
            const auto l = try_current();
            if (l) [[likely]]
                return *l;

            throw_no_active_loop();
        }
        static loop* try_current() noexcept { return current_impl(); }

    private:
        void run_until_complete_impl(std::coroutine_handle<> h, ito::details::base_promise_type& p)
        {
            // If the loop throws while `p` is still queued, unwinding destroys `h`'s frame, and the node in its promise
            // unlinks itself, so a later run of this loop never sees it.
            if (!m_queue.empty())
                m_queue.push_back(p);
            else
                h.resume();

            while (!h.done() && (!m_queue.empty() || !m_timers.empty()))
            {
                if (!m_timers.empty())
                {
                    const auto now = std::chrono::steady_clock::now();
                    while (!m_timers.empty() && m_timers.front().deadline <= now) m_queue.push_back(*m_timers.pop_front().frame.extract());

                    // Nothing moved, so m_timers is still non-empty. A cancelled sleep has already unlinked its timer, so
                    // the front deadline belongs to a frame that's still waiting.
                    if (m_queue.empty())
                    {
                        std::this_thread::sleep_until(m_timers.front().deadline);
                        continue;
                    }
                }

                // Runs only the entries ready when this tick started (including the timers just moved in);
                // anything they schedule waits for the next tick, so timers are checked once per tick.
                // Stops as soon as `h` is done: the rest of the tick stays queued for a later run.
                m_queue.consume([&h, this](details::intrusive_ready_node& node, bool is_last) noexcept {
                    std::optional<std::chrono::steady_clock::time_point> tp{};
                    if (is_last)
                        tp = m_timers.empty() ? std::chrono::steady_clock::time_point{} : m_timers.front().deadline;
                    node.run(tp);
                    return !h.done();
                });
            }
        }

    private:
        details::utils::intrusive_queue<details::intrusive_ready_node> m_queue{};
        // sorted by deadline, earliest first; equal deadlines fire in the order they were set
        details::utils::intrusive_queue<details::timer_node> m_timers{};
    };
} // namespace ito

namespace ito::details
{
    struct loop_internals
    {
        // Queues `node` to run on a later tick. Can't fail: queuing only links the node.
        static void schedule(loop& l, intrusive_ready_node& node) noexcept { l.m_queue.push_back(node); }
    };
} // namespace ito::details
