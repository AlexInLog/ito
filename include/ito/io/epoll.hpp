#pragma once

#include <arpa/inet.h>
#include <ito/assert.hpp>
#include <ito/coro.hpp>
#include <ito/details/ready_node.hpp>
#include <ito/exceptions.hpp>
#include <ito/loop.hpp>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cstring>
#include <utility>

namespace ito::io
{
    class epoll_driver final
    {
    public:
        class descriptor
        {
        public:
            descriptor(const descriptor&)            = delete;
            descriptor& operator=(const descriptor&) = delete;
            descriptor(descriptor&& o) noexcept
                : m_fd{std::exchange(o.m_fd, -1)}
            {
            }

            descriptor& operator=(descriptor&& o) noexcept
            {
                std::swap(m_fd, o.m_fd);
                return *this;
            }

            ~descriptor() noexcept
            {
                if (m_fd >= 0)
                    close(m_fd);
            }

            friend class epoll_driver;

            explicit operator bool() const { return m_fd >= 0; }

        private:
            explicit descriptor(int fd)
                : m_fd{fd}
            {
            }

            int operator*() const { return m_fd; }

        private:
            int m_fd{};
        };

    private:
        struct io_operation_base // NOLINT(cppcoreguidelines-special-member-functions,cppcoreguidelines-virtual-class-destructor)
        {
            virtual void on_wait_done() noexcept = 0;
        };
        struct descriptor_state
        {
            descriptor desc;

            io_operation_base* read_op{};
            io_operation_base* write_op{};
        };

        template<typename TFn, typename TRes = int>
        // NOLINTNEXTLINE(cppcoreguidelines-special-member-functions,cppcoreguidelines-virtual-class-destructor)
        class io_operation : public io_operation_base
        {
        public:
            io_operation(const io_operation&)            = delete;
            io_operation(io_operation&&)                 = delete;
            io_operation& operator=(const io_operation&) = delete;
            io_operation& operator=(io_operation&&)      = delete;

            explicit io_operation(descriptor_state& state, bool is_write, TFn&& fn)
                : m_fn{std::move(fn)}
                , m_state(state)
                , m_is_write(is_write)
            {
            }

            ~io_operation() noexcept { op_ptr() = nullptr; }
            bool await_ready() noexcept { return on_wait_done(); }

            template<std::derived_from<ito::details::base_promise_type> Promise>
            void await_suspend(std::coroutine_handle<Promise> h) noexcept
            {
                m_continuation = &h.promise();

                auto& ptr = op_ptr();
                ITO_ASSERT(!ptr);
                ptr = this;
            }

            [[nodiscard]] TRes await_resume() const { return TRes{m_result}; }

        private:
            void on_wait_done() noexcept override
            {
                if (try_complete())
                    ito::details::loop_internals::schedule(ito::loop::current(), *std::exchange(m_continuation, nullptr));
            }
            bool try_complete() noexcept
            {
                while (true)
                {
                    m_result = m_fn(*m_state.desc);
                    if (m_result >= 0)
                        return true;

                    const auto error = errno;

                    if (error == EINTR)
                        continue;

                    if (error == EAGAIN || error == EWOULDBLOCK)
                        return false;

                    // throw ito::exceptions::ito_exception{"Invalid code"};
                }
            }

        private:
            io_operation_base*& op_ptr() { return m_is_write ? m_state.write_op : m_state.read_op; }

        private:
            TFn                            m_fn;
            descriptor_state&              m_state;
            details::intrusive_ready_node* m_continuation{};
            int                            m_result = -1;
            bool                           m_is_write;
        };


    public:
        class socket
        {
        public:
            socket(const socket&)            = delete;
            socket(socket&&)                 = delete;
            socket& operator=(const socket&) = delete;
            socket& operator=(socket&&)      = delete;

            explicit socket(epoll_driver& driver, descriptor&& fd)
                : m_state{.desc = std::move(fd)}
                , m_driver{driver}
            {
                m_driver.register_descriptor(m_state);
            }

            ~socket() { m_driver.unregister_descriptor(m_state); }

            auto accept(sockaddr* addr, socklen_t* len, int flags = 1)
            {
                auto fn = [=](int fd) {
                    return ::accept4(fd, addr, len, flags | SOCK_NONBLOCK | SOCK_CLOEXEC);
                };
                return io_operation<decltype(fn), descriptor>{m_state, false, std::move(fn)};
            }

        private:
            descriptor_state m_state;
            epoll_driver&    m_driver; // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
        };

        epoll_driver(const epoll_driver&)            = delete;
        epoll_driver(epoll_driver&&)                 = delete;
        epoll_driver& operator=(const epoll_driver&) = delete;
        epoll_driver& operator=(epoll_driver&&)      = delete;
        ~epoll_driver() noexcept                     = default;

        explicit epoll_driver()
            : m_epoll{epoll_create1(0)}
        {
            ITO_ENSURE(*m_epoll >= 0);
        }

        descriptor bind(std::string_view host, uint16_t port)
        {
            auto socket_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            ITO_ENSURE(socket_fd >= 0);

            sockaddr_in socket_info{};
            socket_info.sin_family = AF_INET;
            socket_info.sin_port   = htons(port);
            ITO_ENSURE(parse_ip(AF_INET, host, &socket_info.sin_addr));

            ITO_ENSURE(::bind(socket_fd, reinterpret_cast<sockaddr*>(&socket_info), sizeof(socket_info)) >= 0); // NOLINT
            ITO_ENSURE(::listen(socket_fd, SOMAXCONN) >= 0);
            return descriptor{socket_fd};
        }

    private:
        static bool parse_ip(int af, std::string_view src, void* dst)
        {
            if (src.empty() || src.size() >= INET6_ADDRSTRLEN)
                return false;

            std::array<char, INET6_ADDRSTRLEN> buf{};
            std::memcpy(buf.data(), src.data(), src.size());
            buf[src.size()] = '\0'; // NOLINT

            return inet_pton(af, buf.data(), dst) == 1;
        }

        void register_descriptor(descriptor_state& state)
        {
            if (!state.desc)
                return;

            epoll_event event{};
            event.events   = EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP;
            event.data.ptr = &state;
            ITO_ENSURE(epoll_ctl(*m_epoll, EPOLL_CTL_ADD, *state.desc, &event) == 0);

            if (!m_node.is_linked())
                ito::details::loop_internals::schedule(ito::loop::current(), m_node);
        }

        void unregister_descriptor(descriptor_state& state)
        {
            if (!state.desc)
                return;

            epoll_event event{};
            event.events = EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP;
            ITO_ENSURE(epoll_ctl(*m_epoll, EPOLL_CTL_DEL, *state.desc, &event));
        }

        class wait_node final : public ito::details::intrusive_ready_node
        {
        public:
            explicit wait_node(descriptor& fd) noexcept
                : m_fd{fd}
            {
            }

            void run() noexcept override
            {
                while (true)
                {
                    std::array<epoll_event, 64> events{};
                    auto                        count = epoll_wait(*m_fd, events.data(), static_cast<int>(events.size()), 0);
                    if (count < 0 && errno == EINTR)
                        continue;
                    // if (count < 0)
                    //     throw ito::exceptions::ito_exception{"Broken epoll_wait"};
                    for (size_t i = 0; i < static_cast<size_t>(count); ++i)
                    {
                        const auto& event = events[i]; // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
                        if (event.events & (EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP))
                            process_operation(static_cast<descriptor_state*>(event.data.ptr)->read_op);

                        if (event.events & (EPOLLOUT | EPOLLERR | EPOLLHUP))
                            process_operation(static_cast<descriptor_state*>(event.data.ptr)->write_op);
                    }
                    break;
                }
            }

        private:
            void process_operation(io_operation_base*& op)
            {
                if (auto ptr = std::exchange(op, nullptr))
                    ptr->on_wait_done();
            }

        private:
            const descriptor& m_fd;
        };

    private:
        descriptor m_epoll;
        wait_node  m_node{m_epoll};
    };
} // namespace ito::io
