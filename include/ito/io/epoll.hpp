#pragma once

#include <arpa/inet.h>
#include <ito/assert.hpp>
#include <ito/coro.hpp>
#include <ito/details/ready_node.hpp>
#include <ito/loop.hpp>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <type_traits>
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

            bool read_available{};
            bool write_available{};

            io_operation_base* read_op{};
            io_operation_base* write_op{};

            void process_read()
            {
                read_available = true;
                if (auto ptr = std::exchange(read_op, nullptr))
                    ptr->on_wait_done();
            }
            void process_write()
            {
                write_available = true;
                if (auto ptr = std::exchange(write_op, nullptr))
                    ptr->on_wait_done();
            }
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

            bool await_ready()
            {
                ITO_ENSURE(!op_ptr());
                return try_complete();
            }

            template<std::derived_from<ito::details::base_promise_type> Promise>
            void await_suspend(std::coroutine_handle<Promise> h) noexcept
            {
                m_continuation = &h.promise();

                auto& ptr = op_ptr();
                ITO_ASSERT(!ptr);
                ptr = this;
            }

            [[nodiscard]] TRes await_resume()
            {
                if (m_error)
                    throw std::system_error(m_error, std::generic_category());
                return TRes{m_result};
            }

        private:
            void on_wait_done() noexcept override
            {
                if (try_complete())
                {
                    op_ptr() = nullptr;
                    ito::details::loop_internals::schedule(ito::loop::current(), *std::exchange(m_continuation, nullptr));
                }
            }
            bool try_complete() noexcept
            {
                auto& available = m_is_write ? m_state.write_available : m_state.read_available;
                if (!available)
                    return false;

                while (true)
                {
                    m_result = m_fn(*m_state.desc);
                    if (m_result >= 0)
                        return true;

                    const auto error = errno;

                    if (error == EINTR)
                        continue;

                    if (error == EAGAIN || error == EWOULDBLOCK)
                    {
                        available = false;
                        return false;
                    }

                    m_error = error;
                    return true;
                }
            }

        private:
            io_operation_base*& op_ptr() { return m_is_write ? m_state.write_op : m_state.read_op; }

        private:
            TFn                            m_fn;
            descriptor_state&              m_state;
            details::intrusive_ready_node* m_continuation{};
            std::invoke_result_t<TFn, int> m_result;
            int                            m_error{};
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

            // Borrowed handle. The socket retains ownership.
            [[nodiscard]] int native_handle() const noexcept { return *m_state.desc; }

            // The socket and supplied storage must outlive the await. One read-side
            // operation (accept or recv) and one send can be pending at a time.
            auto accept(sockaddr* addr, socklen_t* len, int flags = 0)
            {
                auto fn = [=](int fd) {
                    return ::accept4(fd, addr, len, flags | SOCK_NONBLOCK | SOCK_CLOEXEC);
                };
                return io_operation<decltype(fn), descriptor>{m_state, false, std::move(fn)};
            }

            // A receive can be short. Zero on a nonempty buffer means EOF.
            auto recv(std::span<char> buffer)
            {
                auto fn = [buffer](int fd) {
                    return ::recv(fd, buffer.data(), buffer.size(), 0);
                };
                return io_operation<decltype(fn), ssize_t>{m_state, false, std::move(fn)};
            }

            // A send can be short. The caller retains the unsent suffix.
            auto send(std::span<const char> buffer)
            {
                auto fn = [buffer](int fd) {
                    return ::send(fd, buffer.data(), buffer.size(), MSG_NOSIGNAL);
                };
                return io_operation<decltype(fn), ssize_t>{m_state, true, std::move(fn)};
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
            descriptor socket_fd{::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0)};
            ITO_ENSURE(socket_fd);

            sockaddr_in socket_info{};
            socket_info.sin_family = AF_INET;
            socket_info.sin_port   = htons(port);
            ITO_ENSURE(parse_ip(AF_INET, host, &socket_info.sin_addr));

            ITO_ENSURE(::bind(*socket_fd, reinterpret_cast<sockaddr*>(&socket_info), sizeof(socket_info)) >= 0); // NOLINT
            ITO_ENSURE(::listen(*socket_fd, SOMAXCONN) >= 0);
            return socket_fd;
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

            const auto result = epoll_ctl(*m_epoll, EPOLL_CTL_DEL, *state.desc, nullptr);
            ITO_ASSERT(result == 0);
            static_cast<void>(result);
        }

        class wait_node final : public ito::details::intrusive_ready_node
        {
        public:
            explicit wait_node(descriptor& fd) noexcept
                : m_fd{fd}
            {
            }

            void run(std::optional<std::chrono::steady_clock::time_point> could_block_till) noexcept override
            {
                while (true)
                {
                    std::array<epoll_event, 64> events{};
                    std::chrono::milliseconds   timeout{};
                    if (!could_block_till.has_value())
                        timeout = std::chrono::milliseconds::zero();
                    else if (could_block_till.value() == std::chrono::steady_clock::time_point{})
                        timeout = std::chrono::milliseconds{-1};
                    else
                    {
                        auto diff = std::chrono::duration_cast<std::chrono::milliseconds>(
                            could_block_till.value() - std::chrono::steady_clock::now()
                        );
                        timeout = std::max(diff, std::chrono::milliseconds::zero());
                    }
                    auto count = epoll_wait(
                        *m_fd,
                        events.data(),
                        static_cast<int>(events.size()),
                        static_cast<int>(std::min(timeout.count(), static_cast<decltype(timeout.count())>(std::numeric_limits<int>::max())))
                    );
                    if (count < 0 && errno == EINTR)
                        continue;
                    ITO_ASSERT(count >= 0);
                    for (int i = 0; i < count; ++i)
                    {
                        const auto& event =
                            events[static_cast<std::size_t>(i)]; // NOLINT(cppcoreguidelines-pro-bounds-constant-array-index)
                        if (event.events & (EPOLLIN | EPOLLRDHUP | EPOLLERR | EPOLLHUP))
                            static_cast<descriptor_state*>(event.data.ptr)->process_read();

                        if (event.events & (EPOLLOUT | EPOLLERR | EPOLLHUP))
                            static_cast<descriptor_state*>(event.data.ptr)->process_write();
                    }
                    break;
                }

                ito::details::loop_internals::schedule(ito::loop::current(), *this);
            }

        private:
            const descriptor& m_fd;
        };

    private:
        descriptor m_epoll;
        wait_node  m_node{m_epoll};
    };
} // namespace ito::io
