#pragma once

#include <ito/details/ready_node.hpp>
#include <ito/details/utils/outcome.hpp>
#include <ito/details/utils/raii_coroutine_handle.hpp>
#include <ito/exceptions.hpp>
#include <ito/fwd.hpp>

#include <coroutine>
#include <exception>
#include <utility>

namespace ito
{
    namespace details
    {
        [[noreturn]] inline void throw_empty_coro()
        {
            throw exceptions::invalid_coro_handle_state{"no coroutine handle when trying to co_await coro"};
        }

        struct base_promise_type : public intrusive_ready_node
        {
            base_promise_type(const base_promise_type&)            = delete;
            base_promise_type(base_promise_type&&)                 = delete;
            base_promise_type& operator=(const base_promise_type&) = delete;
            base_promise_type& operator=(base_promise_type&&)      = delete;

            struct continuation_t
            {
                std::coroutine_handle<>     h = std::noop_coroutine();
                auto_discard_ready_node_ptr node{};
            };

            continuation_t continuation{};
            bool           detached{};

            static constexpr std::suspend_always initial_suspend() noexcept { return {}; }

            [[nodiscard]] auto final_suspend() noexcept
            {
                struct awaitable
                {
                    std::coroutine_handle<> continuation{};
                    bool                    detached{};

                    constexpr bool        await_ready() noexcept { return detached; }
                    [[nodiscard]] auto    await_suspend(std::coroutine_handle<>) const noexcept { return continuation; }
                    static constexpr void await_resume() noexcept { }
                };
                continuation.node.extract();
                return awaitable{.continuation = continuation.h, .detached = detached};
            }

        protected:
            using intrusive_ready_node::intrusive_ready_node;

            // The coroutine frame destroys the concrete promise.
            ~base_promise_type() noexcept = default;
        };

        template<typename T>
        struct typed_promise_type
            : public details::base_promise_type
            , protected ito::details::utils::outcome<T>
        {
            void unhandled_exception() { this->replace_with_exception(std::current_exception()); }

            using ito::details::utils::outcome<T>::get_result;
            using ito::details::utils::outcome<T>::is_ready;

        protected:
            using base_promise_type::base_promise_type;

            ~typed_promise_type() noexcept = default;

        public:
            typed_promise_type(const typed_promise_type&)            = delete;
            typed_promise_type(typed_promise_type&&)                 = delete;
            typed_promise_type& operator=(const typed_promise_type&) = delete;
            typed_promise_type& operator=(typed_promise_type&&)      = delete;
        };

        template<typename T>
        struct promise_type : public typed_promise_type<T>
        {
            void return_value(T&& v) { this->set_result(std::move(v)); }
            void return_value(const T& v) { this->set_result(v); }

        protected:
            using typed_promise_type<T>::typed_promise_type;

            ~promise_type() noexcept = default;

        public:
            promise_type(const promise_type&)            = delete;
            promise_type(promise_type&&)                 = delete;
            promise_type& operator=(const promise_type&) = delete;
            promise_type& operator=(promise_type&&)      = delete;
        };

        template<>
        struct promise_type<void> : public typed_promise_type<void>
        {
            void return_void() { this->set_result(); }

        protected:
            using typed_promise_type<void>::typed_promise_type;

            ~promise_type() noexcept = default;

        public:
            promise_type(const promise_type&)            = delete;
            promise_type(promise_type&&)                 = delete;
            promise_type& operator=(const promise_type&) = delete;
            promise_type& operator=(promise_type&&)      = delete;
        };
    } // namespace details

    template<typename T = void>
    class [[nodiscard("ito::coro object can't be discarded")]] coro final
    {
    public:
        friend class ito::loop;

        struct promise_type final : public details::promise_type<T>
        {
            promise_type() noexcept
                : details::promise_type<T>{g_S_OPS}
            {
            }
            coro get_return_object() { return coro{std::coroutine_handle<promise_type>::from_promise(*this)}; }

        private:
            // from_promise() needs the concrete promise object.
            static void invoke(details::intrusive_ready_node& self, std::optional<std::chrono::steady_clock::time_point>) noexcept
            {
                std::coroutine_handle<promise_type>::from_promise(static_cast<promise_type&>(self)).resume();
            }

            static void discard(details::intrusive_ready_node& self) noexcept
            {
                auto& s = static_cast<promise_type&>(self);
                if (s.detached)
                    std::coroutine_handle<promise_type>::from_promise(s).destroy();
            }

            constexpr static details::intrusive_ready_node::ops g_S_OPS{.invoke = &invoke, .discard = &discard};
        };

        struct awaitable
        {
            details::utils::raii_coroutine_handle<promise_type> _h;

            constexpr bool await_ready() noexcept { return _h->is_ready(); }

            template<std::derived_from<details::base_promise_type> Promise>
            auto await_suspend(std::coroutine_handle<Promise> h)
            {
                _h->continuation =
                    details::base_promise_type::continuation_t{.h = h, .node = details::auto_discard_ready_node_ptr{&h.promise()}};
                return _h.get();
            }
            T await_resume() { return _h->get_result(); }
        };


        auto operator co_await() && { return awaitable{std::move(*this).detach()}; }

    private:
        explicit coro(std::coroutine_handle<promise_type> h)
            : m_h{h}
        {
        }

        details::utils::raii_coroutine_handle<promise_type> detach() &&
        {
            if (m_h) [[likely]]
                return std::move(m_h);

            details::throw_empty_coro();
        }

    private:
        details::utils::raii_coroutine_handle<promise_type> m_h{};
    };
} // namespace ito
