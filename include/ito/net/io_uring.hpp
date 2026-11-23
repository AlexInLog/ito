#pragma once

#include "ito/details/utils/move_only_callback.hpp"
#include "ito/loop.hpp"

#include <ito/assert.hpp>
#include <ito/async/future.hpp>
#include <ito/coro.hpp>
#include <liburing.h>
#include <netinet/in.h>
#include <unistd.h>

#include <functional>
#include <memory>

struct sockaddr;

namespace ito::net::io_uring
{

    class io_scheduler
    {
    public:
        io_scheduler(const io_scheduler&)            = delete;
        io_scheduler(io_scheduler&&)                 = delete;
        io_scheduler& operator=(const io_scheduler&) = delete;
        io_scheduler& operator=(io_scheduler&&)      = delete;

        explicit io_scheduler(size_t queue_size = 4096) { ITO_ENSURE(io_uring_queue_init(queue_size, &m_ring, 0) >= 0); }
        ~io_scheduler() noexcept { io_uring_queue_exit(&m_ring); }

        ito::coro<int> accept(int fd, sockaddr* addr, socklen_t* len)
        {
            auto& queue = get_queue();
            io_uring_prep_accept(&queue, fd, addr, len, 0);
            auto [p, f] = ito::async::promise<int>::create();
            io_uring_sqe_set_data64(&queue, reinterpret_cast<uint64_t>(&p)); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
            ITO_ENSURE(io_uring_submit(&m_ring));

            std::optional<ito::scheduled_callback>                   cb{};
            std::function<ito::details::utils::move_only_callback()> make_lambda{};
            make_lambda = [&]() {
                return ito::details::utils::move_only_callback{[&]() noexcept {
                    cb.reset();
                    if (p.is_settled())
                        return;

                    struct io_uring_cqe* cqe{};
                    unsigned             head{};
                    size_t               count{};
                    io_uring_for_each_cqe(&m_ring, head, cqe)
                    {
                        auto* data = reinterpret_cast<decltype(p)*>(cqe->user_data); // NOLINT
                        ITO_ENSURE(data);
                        p.set_result(cqe->res);
                        count++;
                    }

                    io_uring_cq_advance(&m_ring, count);

                    if (!p.is_settled())
                    {
                        cb.emplace(ito::loop::current().schedule(make_lambda()));
                    }
                }};
            };
            cb.emplace(ito::loop::current().schedule(make_lambda()));
            co_return co_await std::move(f);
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


    private:
        struct io_uring m_ring{};
    };
} // namespace ito::net::io_uring
