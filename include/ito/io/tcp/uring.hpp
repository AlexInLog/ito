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

#pragma once

#include "ito/loop.hpp"

#include <ito/assert.hpp>
#include <ito/async/future.hpp>
#include <liburing.h>
#include <netinet/in.h>
#include <unistd.h>

#include <coroutine>

namespace ito::io::tcp
{
    class uring_driver
    {
    private:
        struct io_awaible_base
        {
            bool await_ready() noexcept { return false; }
            auto await_resume() { return m_result; }

            auto on_resolve(int value)
            {
                m_result = value;
                ito::details::loop_internals::schedule(ito::loop::current(), *std::exchange(m_continuation, nullptr));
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
        uring_driver(const uring_driver&)            = delete;
        uring_driver(uring_driver&&)                 = delete;
        uring_driver& operator=(const uring_driver&) = delete;
        uring_driver& operator=(uring_driver&&)      = delete;

        explicit uring_driver(size_t queue_size = 4096) { ITO_ENSURE(io_uring_queue_init(queue_size, &m_ring, 0) >= 0); }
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
                    driver->m_inflight += 1;
                    driver->ensure_scheduled();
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

        void ensure_scheduled()
        {
            if (m_callback)
                return;

            m_callback.emplace(ito::loop::current().schedule([&]() noexcept {
                ITO_ENSURE(io_uring_submit(&m_ring) >= 0);

                m_callback.reset();

                struct io_uring_cqe* cqe{};
                unsigned             head{};
                size_t               count{};
                io_uring_for_each_cqe(&m_ring, head, cqe)
                {
                    auto* data = reinterpret_cast<io_awaible_base*>(cqe->user_data); // NOLINT
                    ITO_ENSURE(data);
                    data->on_resolve(cqe->res);
                    count++;
                }

                io_uring_cq_advance(&m_ring, count);

                m_inflight -= count;

                if (m_inflight)
                    ensure_scheduled();
            }));
        }

    private:
        io_uring                               m_ring{};
        std::optional<ito::scheduled_callback> m_callback{};
        size_t                                 m_inflight{};
    };
}; // namespace ito::io::tcp
