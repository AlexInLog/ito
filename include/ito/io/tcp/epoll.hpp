#pragma once

#include "ito/async/future.hpp"
#include "ito/exceptions.hpp"
#include "ito/loop.hpp"

#include <arpa/inet.h>
#include <ito/assert.hpp>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <utility>

namespace ito::io::tcp
{
    class epoll_tcp
    {
    public:
        epoll_tcp(const epoll_tcp&)            = delete;
        epoll_tcp(epoll_tcp&&)                 = delete;
        epoll_tcp& operator=(const epoll_tcp&) = delete;
        epoll_tcp& operator=(epoll_tcp&&)      = delete;

        epoll_tcp()
            : m_fd{epoll_create1(0)}
        {
            ITO_ENSURE(m_fd >= 0);
        }
        ~epoll_tcp() noexcept
        {
            if (m_fd >= 0)
                close(m_fd);
        }

        class socket
        {
        public:
            ~socket() noexcept { destroy(); }
            socket(const socket&)            = delete;
            socket& operator=(const socket&) = delete;

            socket(socket&& o) noexcept
                : m_fd(std::exchange(o.m_fd, -1))
            {
            }

            socket& operator=(socket&& o) noexcept
            {
                destroy();
                m_fd = std::exchange(o.m_fd, -1);
                return *this;
            }

            friend class epoll_tcp;

        private:
            explicit socket(int fd)
                : m_fd{fd}
            {
            }


            void destroy() noexcept
            {
                if (m_fd >= 0)
                    close(m_fd);
            }

        private:
            int m_fd{};
        };


        socket bind(std::string_view host, uint16_t port)
        {
            auto socket_fd = ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
            ITO_ENSURE(socket_fd >= 0);

            sockaddr_in socket_info{};
            socket_info.sin_family = AF_INET;
            socket_info.sin_port   = htons(port);
            ITO_ENSURE(parse_ip(AF_INET, host, &socket_info.sin_addr));

            ITO_ENSURE(::bind(socket_fd, reinterpret_cast<sockaddr*>(&socket_info), sizeof(socket_info)) >= 0); // NOLINT
            ITO_ENSURE(::listen(socket_fd, SOMAXCONN) >= 0);
            return socket{socket_fd};
        }

        auto accept(socket& s)
        {
            ITO_ENSURE(s.m_fd >= 0);
            while (true)
            {
                auto client_fd = ::accept4(s.m_fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);

                if (client_fd >= 0)
                    return socket{client_fd};

                const auto error = errno;

                if (error == EINTR)
                    continue;

                if (error == EAGAIN || error == EWOULDBLOCK)
                {
                    co_await wait;
                    continue;
                }
                throw ito::exceptions::ito_exception{"Invalid errno for accept4"};
            }
        }

    private:
        bool parse_ip(int af, std::string_view src, void* dst)
        {
            // INET6_ADDRSTRLEN обычно равен 46 (45 символов + '\0')
            if (src.empty() || src.size() >= INET6_ADDRSTRLEN)
            {
                return false;
            }

            std::array<char, INET6_ADDRSTRLEN> buf{};
            std::memcpy(buf.data(), src.data(), src.size());
            buf[src.size()] = '\0'; // NOLINT

            return inet_pton(af, buf.data(), dst) == 1;
        }

    private:
        int                                    m_fd = -1;
        std::optional<ito::scheduled_callback> m_schedule{};
        static constexpr size_t                g_MAX_EVENTS = 10;
    };
} // namespace ito::io::tcp
