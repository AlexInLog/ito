#pragma once

#include "ito/details/ready_node.hpp"

#include <ito/coro.hpp>
#include <ito/details/utils/raii_coroutine_handle.hpp>
#include <ito/fwd.hpp>

namespace ito
{
    // An exception escaping the task's coroutine is stored in its promise and rethrown by `co_await`. If the task is
    // destroyed without being awaited, that exception is dropped silently: nothing logs or reports it.
    template<typename T>
    class [[nodiscard("ito::task can't be discarded")]] task final
    {
    private:
        explicit task(details::utils::raii_coroutine_handle<> h) noexcept
            : m_h{std::move(h)}
        {
        }

    public:
        friend class ito::loop;

        task(task&&) noexcept = default;
        ~task() noexcept      = default;

        task& operator=(const task&) = delete;
        task& operator=(task&&)      = delete;
        task(const task&)            = delete;

        struct awaitable
        {
            details::utils::raii_coroutine_handle<> _h;

        private:
            typename coro<T>::promise_type& cast() { return _h.get<typename coro<T>::promise_type>().promise(); }

        public:
            constexpr bool await_ready() noexcept { return cast().is_ready(); }

            template<std::derived_from<details::base_promise_type> Promise>
            auto await_suspend(std::coroutine_handle<Promise> h)
            {
                cast().continuation =
                    details::base_promise_type::continuation_t{.h = h, .node = details::auto_discard_ready_node_ptr{&h.promise()}};
                return;
            }

            T await_resume() { return cast().get_result(); }
        };

        auto operator co_await() &&
        {

            if (m_h) [[likely]]
                return awaitable{std::move(m_h)};

            details::throw_empty_coro();
        }

    private:
        details::utils::raii_coroutine_handle<> m_h;
    };
} // namespace ito
