// #pragma once
//
// #include "ito/loop.hpp"
//
// #include <ito/assert.hpp>
// #include <ito/async/future.hpp>
// #include <liburing.h>
// #include <netinet/in.h>
// #include <unistd.h>
//
// namespace ito::io::tcp
// {
//     class uring_driver
//     {
//     public:
//         uring_driver(const uring_driver&)            = delete;
//         uring_driver(uring_driver&&)                 = delete;
//         uring_driver& operator=(const uring_driver&) = delete;
//         uring_driver& operator=(uring_driver&&)      = delete;
//
//         explicit uring_driver(size_t queue_size = 4096) { ITO_ENSURE(io_uring_queue_init(queue_size, &m_ring, 0) >= 0); }
//         ~uring_driver() noexcept { io_uring_queue_exit(&m_ring); }
//
//         ito::coro<int> accept(int fd, sockaddr* addr, socklen_t* len)
//         {
//             auto& q = get_queue();
//             io_uring_prep_accept(&q, fd, addr, len, 0);
//             auto [p, f] = ito::async::promise<int>::create();
//             io_uring_sqe_set_data64(&q, reinterpret_cast<uint64_t>(&p)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
//             ++m_inflight;
//
//             ensure_scheduled();
//             co_return co_await std::move(f);
//         }
//
//         ito::coro<int> recv(int fd, void* buf, size_t size, int flags = 0)
//         {
//             auto& q = get_queue();
//             io_uring_prep_recv(&q, fd, buf, size, flags);
//             auto [p, f] = ito::async::promise<int>::create();
//             io_uring_sqe_set_data64(&q, reinterpret_cast<uint64_t>(&p)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
//             ++m_inflight;
//
//             ensure_scheduled();
//             co_return co_await std::move(f);
//         }
//
//         ito::coro<int> send(int fd, const void* buf, size_t size, int flags = 0)
//         {
//             auto& q = get_queue();
//             io_uring_prep_send(&q, fd, buf, size, flags);
//             auto [p, f] = ito::async::promise<int>::create();
//             io_uring_sqe_set_data64(&q, reinterpret_cast<uint64_t>(&p)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
//             ++m_inflight;
//
//             ensure_scheduled();
//             co_return co_await std::move(f);
//         }
//
//     private:
//         io_uring_sqe& get_queue()
//         {
//             auto* queue = io_uring_get_sqe(&m_ring);
//             if (!queue)
//             {
//                 ITO_ENSURE(io_uring_submit(&m_ring) > 0);
//                 queue = io_uring_get_sqe(&m_ring);
//             }
//             ITO_ENSURE(queue);
//             return *queue;
//         }
//
//         void ensure_scheduled()
//         {
//             if (m_callback)
//                 return;
//
//             m_callback.emplace(ito::loop::current().schedule([&]() noexcept {
//                 ITO_ENSURE(io_uring_submit(&m_ring) >= 0);
//
//                 m_callback.reset();
//
//                 struct io_uring_cqe* cqe{};
//                 unsigned             head{};
//                 size_t               count{};
//                 io_uring_for_each_cqe(&m_ring, head, cqe)
//                 {
//                     auto* data = reinterpret_cast<ito::async::promise<int>*>(cqe->user_data); // NOLINT
//                     ITO_ENSURE(data);
//                     data->set_result(cqe->res);
//                     count++;
//                 }
//
//                 io_uring_cq_advance(&m_ring, count);
//
//                 m_inflight -= count;
//
//                 if (m_inflight)
//                     ensure_scheduled();
//             }));
//         }
//
//     private:
//         io_uring                               m_ring{};
//         std::optional<ito::scheduled_callback> m_callback{};
//         size_t                                 m_inflight{};
//     };
// }; // namespace ito::io::tcp
//
// ===================================================================================
#pragma once

#include "ito/details/ready_node.hpp"
#include "ito/loop.hpp"

#include <ito/assert.hpp>
#include <ito/async/future.hpp>
#include <liburing.h>
#include <netinet/in.h>
#include <unistd.h>

#include <cerrno>
#include <coroutine>
#include <cstdint>

namespace ito::io::tcp
{
    class uring_driver final : private ito::details::intrusive_ready_node
    {
    private:
        struct io_awaible_base
        {
            bool await_ready() noexcept { return false; }
            auto await_resume() { return m_result; }

            auto on_resolve(int value, ito::loop& loop)
            {
                m_result = value;
                ito::details::loop_internals::schedule(loop, *std::exchange(m_continuation, nullptr));
            }

            ito::details::intrusive_ready_node* m_continuation{};
            int                                 m_result{};
        };

        template<typename Der>
        struct io_awaible : public io_awaible_base
        {
            io_awaible() = default;

            // Typed handle: resolving the promise queues the awaiting frame's own node, which only ito coroutines have.
            template<std::derived_from<ito::details::base_promise_type> Promise>
            void await_suspend(std::coroutine_handle<Promise> h) noexcept
            {
                m_continuation = &h.promise();
                static_cast<Der*>(this)->run();
            }
        };

    public:
        struct pump_stats
        {
            std::uint64_t passes{};
            std::uint64_t empty_passes{};
            std::uint64_t completions{};
            std::uint64_t wait_calls{};
            std::uint64_t cq_ready_at_wait{};
        };

        enum class wait_mode
        {
            when_idle,
            cq_first,
            split,
            drain_first,
            poll
        };

        enum class cq_mode
        {
            snapshot,
            peek_each
        };

        uring_driver(const uring_driver&)            = delete;
        uring_driver(uring_driver&&)                 = delete;
        uring_driver& operator=(const uring_driver&) = delete;
        uring_driver& operator=(uring_driver&&)      = delete;

        // Optional counters are updated on the loop thread. The sink must outlive the driver.
        explicit uring_driver(
            size_t      queue_size = 4096,
            pump_stats* stats      = nullptr,
            wait_mode   mode       = wait_mode::when_idle,
            cq_mode     cq         = cq_mode::snapshot
        )
            : m_stats{stats}
            , m_wait_mode{mode}
            , m_cq_mode{cq}
        {
            ITO_ENSURE(io_uring_queue_init(queue_size, &m_ring, 0) >= 0);
        }
        ~uring_driver() noexcept { io_uring_queue_exit(&m_ring); }

        template<typename TFn>
            requires std::invocable<TFn, io_uring_sqe&>
        auto prepare_awaitable(TFn&& fn)
        {
            struct awaitable : public io_awaible<awaitable>
            {
                awaitable(TFn&& fn, uring_driver* driver)
                    : io_awaible<awaitable>{}
                    , fn{std::move(fn)}
                    , driver{driver}
                {
                }

                TFn           fn;
                uring_driver* driver{};

                void run()
                {
                    auto& q = driver->get_queue();
                    std::move(fn)(q);
                    io_uring_sqe_set_data64(
                        &q,
                        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast)
                        reinterpret_cast<uint64_t>(static_cast<io_awaible_base*>(this))
                    );
                    driver->on_sqe_prepared();
                }
            };
            return awaitable{std::forward<TFn>(fn), this};
        }

        auto accept(int fd, sockaddr* addr, socklen_t* len, int flags = 0)
        {
            return prepare_awaitable([=](io_uring_sqe& q) { io_uring_prep_accept(&q, fd, addr, len, flags); });
        }

        auto recv(int fd, void* buf, size_t size, int flags = 0)
        {
            return prepare_awaitable([=](io_uring_sqe& q) { io_uring_prep_recv(&q, fd, buf, size, flags); });
        }

        auto send(int fd, const void* buf, size_t size, int flags = 0)
        {
            return prepare_awaitable([=](io_uring_sqe& q) { io_uring_prep_send(&q, fd, buf, size, flags); });
        }

    private:
        class submit_node final : public ito::details::intrusive_ready_node
        {
        public:
            explicit submit_node(uring_driver& driver) noexcept
                : m_driver{driver}
            {
            }

            void run(bool) noexcept override
            {
                auto&     ring      = m_driver.m_ring;
                const int submitted = io_uring_submit(&ring);
                ITO_ENSURE(submitted >= 0 || submitted == -EINTR);
                if (io_uring_sq_ready(&ring) != 0)
                    ito::details::loop_internals::schedule(m_driver.m_loop, *this);
            }

        private:
            uring_driver& m_driver;
        };

        void on_sqe_prepared() noexcept
        {
            // One queued submit node can flush all SQEs prepared before it runs.
            if (m_wait_mode == wait_mode::split && !m_submit.is_linked())
                ito::details::loop_internals::schedule(m_loop, m_submit);
            if (m_inflight++ == 0)
                schedule_self();
        }

        io_uring_sqe& get_queue()
        {
            auto* queue = io_uring_get_sqe(&m_ring);
            if (!queue)
            {
                ITO_ENSURE(io_uring_submit(&m_ring) > 0);
                queue = io_uring_get_sqe(&m_ring);
            }
            ITO_ENSURE(queue);

            return *queue;
        }

        void resolve(const io_uring_cqe& cqe) noexcept
        {
            auto* data = reinterpret_cast<io_awaible_base*>(cqe.user_data); // NOLINT
            ITO_ENSURE(data);
            data->on_resolve(cqe.res, m_loop);
        }

        size_t drain_snapshot() noexcept
        {
            io_uring_cqe* cqe{};
            unsigned      head{};
            size_t        count{};
            io_uring_for_each_cqe(&m_ring, head, cqe)
            {
                resolve(*cqe);
                ++count;
            }
            io_uring_cq_advance(&m_ring, count);
            return count;
        }

        size_t drain_peek(io_uring_cqe* cqe, int result) noexcept
        {
            constexpr size_t batch_limit = 128;
            size_t           count{};
            while (result == 0)
            {
                resolve(*cqe);
                io_uring_cqe_seen(&m_ring, cqe);
                if (++count == batch_limit)
                    return count;
                result = io_uring_peek_cqe(&m_ring, &cqe);
            }
            ITO_ENSURE(result == -EAGAIN || result == -EINTR);
            return count;
        }

        void run(bool may_block) noexcept override
        {
            const bool           drain_first        = m_wait_mode == wait_mode::drain_first;
            const bool           submit_after_drain = drain_first && io_uring_sq_ready(&m_ring) != 0;
            const bool           can_wait           = may_block && m_wait_mode != wait_mode::poll && m_inflight != 0 && !submit_after_drain;
            const bool           cq_ready = can_wait && (m_wait_mode == wait_mode::cq_first || m_stats) && io_uring_cq_ready(&m_ring) != 0;
            const bool           wait     = can_wait && !(m_wait_mode == wait_mode::cq_first && cq_ready);
            struct io_uring_cqe* cqe{};
            int                  cqe_result{};
            if (m_wait_mode == wait_mode::split || drain_first)
            {
                // A separate submit node or pending SQEs in drain-first mode preclude waiting here.
                cqe_result = wait ? io_uring_wait_cqe(&m_ring, &cqe) : io_uring_peek_cqe(&m_ring, &cqe);
                ITO_ENSURE(cqe_result == 0 || cqe_result == -EINTR || (!wait && cqe_result == -EAGAIN));
            }
            else
            {
                const int submitted = wait ? io_uring_submit_and_wait(&m_ring, 1) : io_uring_submit(&m_ring);
                ITO_ENSURE(submitted >= 0 || submitted == -EINTR);
                if (m_cq_mode == cq_mode::peek_each)
                    cqe_result = io_uring_peek_cqe(&m_ring, &cqe);
            }

            const auto count = m_cq_mode == cq_mode::peek_each ? drain_peek(cqe, cqe_result) : drain_snapshot();

            if (submit_after_drain)
            {
                const int submitted = io_uring_submit(&m_ring);
                ITO_ENSURE(submitted >= 0 || submitted == -EINTR);
            }

            if (m_stats)
            {
                ++m_stats->passes;
                m_stats->empty_passes += (count == 0);
                m_stats->completions += count;
                m_stats->wait_calls += wait;
                m_stats->cq_ready_at_wait += cq_ready;
            }

            m_inflight -= count;

            if (m_inflight)
                schedule_self();
        }

        void schedule_self() { ito::details::loop_internals::schedule(m_loop, *this); }

    private:
        io_uring    m_ring{};
        size_t      m_inflight{};
        ito::loop&  m_loop = ito::loop::current();
        pump_stats* m_stats{};
        wait_mode   m_wait_mode{};
        cq_mode     m_cq_mode{};
        submit_node m_submit{*this};
    };
}; // namespace ito::io::tcp
