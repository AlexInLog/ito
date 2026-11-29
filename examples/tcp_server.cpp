#include <ito/assert.hpp>
#include <ito/coro.hpp>
#include <ito/io/tcp/uring.hpp>
#include <ito/loop.hpp>
#include <netinet/in.h>
#include <sys/socket.h>
// #include <arpa/inet.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <iostream>
#include <string_view>
#include <thread>

int raw_tcp()
{
    auto socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    ITO_ENSURE(socket_fd >= 0);

    sockaddr_in socket_info{};
    socket_info.sin_family      = AF_INET;
    socket_info.sin_port        = htons(8888);
    socket_info.sin_addr.s_addr = INADDR_ANY;

    ITO_ENSURE(bind(socket_fd, reinterpret_cast<sockaddr*>(&socket_info), sizeof(socket_info)) >= 0); // NOLINT
    ITO_ENSURE(listen(socket_fd, SOMAXCONN) >= 0);

    std::vector<std::jthread> tasks{};

    while (true)
    {
        sockaddr_in client{};
        socklen_t   client_size = sizeof(client);

        auto client_socket = accept(socket_fd, reinterpret_cast<sockaddr*>(&client), &client_size); // NOLINT
        ITO_ENSURE(client_socket >= 0);

        tasks.push_back(std::jthread{[client_socket]() {
            std::array<char, 100> buf{};
            // std::cout << "New connect\n";

            while (true)
            {
                auto n = recv(client_socket, buf.data(), buf.size(), 0);
                if (n <= 0)
                    break;
                // std::cout << "Get " << std::string_view{buf.data(), static_cast<size_t>(n)} << "\n";

                constexpr char   reply[] = "+OK\r\n\r\n";
                std::string_view remaining{reply, sizeof(reply)};
                while (!remaining.empty())
                {
                    const auto written = send(client_socket, remaining.data(), remaining.size(), MSG_NOSIGNAL);
                    if (written < 0 && errno == EINTR)
                        continue;
                    if (written <= 0)
                        break;
                    remaining.remove_prefix(static_cast<std::size_t>(written));
                }
                if (!remaining.empty())
                    break;
            }

            // std::cout << "Close connect\n";
            close(client_socket);
        }});
    }

    close(socket_fd);
}


ito::coro<void> coro_tcp()
{
    ito::io::tcp::uring_driver tcp{};

    auto socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    ITO_ENSURE(socket_fd >= 0);

    sockaddr_in socket_info{};
    socket_info.sin_family      = AF_INET;
    socket_info.sin_port        = htons(8888);
    socket_info.sin_addr.s_addr = INADDR_ANY;

    ITO_ENSURE(bind(socket_fd, reinterpret_cast<sockaddr*>(&socket_info), sizeof(socket_info)) >= 0); // NOLINT
    ITO_ENSURE(listen(socket_fd, SOMAXCONN) >= 0);

    std::vector<ito::task<void>> tasks{};

    while (true)
    {
        sockaddr_in client{};
        socklen_t   client_size = sizeof(client);

        auto client_socket = co_await tcp.accept(socket_fd, reinterpret_cast<sockaddr*>(&client), &client_size); // NOLINT
        ITO_ENSURE(client_socket >= 0);

        tasks.push_back(ito::loop::current().create_task([](ito::io::tcp::uring_driver& tcp, int client_socket) -> ito::coro<void> {
            std::array<char, 100> buf{};
            // std::cout << client_socket << " New connect\n";

            while (true)
            {
                auto n = co_await tcp.recv(client_socket, buf.data(), buf.size());
                if (n <= 0)
                    break;
                // std::cout << client_socket << " Get " << std::string_view{buf.data(), static_cast<size_t>(n)} << "\n";

                constexpr char   reply[] = "+OK\r\n\r\n";
                std::string_view remaining{reply, sizeof(reply)};
                while (!remaining.empty())
                {
                    const auto written = co_await tcp.send(client_socket, remaining.data(), remaining.size(), MSG_NOSIGNAL);
                    if (written < 0 && errno == EINTR)
                        continue;
                    if (written <= 0)
                        break;
                    remaining.remove_prefix(static_cast<std::size_t>(written));
                }
                if (!remaining.empty())
                    break;
            }

            // std::cout << client_socket << " Close connect\n";
            close(client_socket);
        }(tcp, client_socket)));
    }

    close(socket_fd);
}

int main()
{
    ito::loop{}.run_until_complete(coro_tcp());
    // raw_tcp();
}


/*
/CORO:
~/Coding/ito main *10 !2 ?2 ❯ valkey-benchmark -p 8888 -t PING -q -n 1000 -c 1000 20:02:24 WARNING: Could not fetch server CONFIG
PING_INLINE: 83333.34 requests per second, p50=5.831 msec
PING_MBULK: 124999.99 requests per second, p50=4.183 msec

THREADS:
~/Coding/ito main *10 !2 ?2 ❯ valkey-benchmark -p 8888 -t PING -q -n 1000 -c 1000 20:02:33 WARNING: Could not fetch server CONFIG
PING_INLINE: 71428.57 requests per second, p50=6.983 msec
PING_MBULK: 100000.00 requests per second, p50=5.455 msec


CORO:
~/Coding/ito try_uring_v2 *10 !1 ❯ valkey-benchmark -p 8888 -t PING -q -n 1000 -c 1000
WARNING: Could not fetch server CONFIG
PING_INLINE: 90909.09 requests per second, p50=5.287 msec
PING_MBULK: 142857.14 requests per second, p50=3.871 msec

~/Coding/ito try_uring_v2 *10 !1 ❯ valkey-benchmark -p 8888 -t PING -q -n 1000 -c 1000
WARNING: Could not fetch server CONFIG
PING_INLINE: 90909.09 requests per second, p50=5.775 msec
PING_MBULK: 142857.14 requests per second, p50=3.839 msec

~/Coding/ito try_uring_v2 *10 !1 ❯ valkey-benchmark -p 8888 -t PING -q -n 1000 -c 1000
WARNING: Could not fetch server CONFIG
PING_INLINE: 90909.09 requests per second, p50=5.527 msec
PING_MBULK: 124999.99 requests per second, p50=4.263 msec


OPTIMIED AWAITABLE:
~/C/ito try_uring_v2 *10 !2 ❯ valkey-benchmark -p 8888 -t PING -q -n 1000 -c 1000
WARNING: Could not fetch server CONFIG
PING_INLINE: 90909.09 requests per second, p50=5.367 msec
PING_MBULK: 124999.99 requests per second, p50=3.871 msec

~/Coding/ito try_uring_v2 *10 !2 ❯ valkey-benchmark -p 8888 -t PING -q -n 1000 -c 1000
WARNING: Could not fetch server CONFIG
PING_INLINE: 90909.09 requests per second, p50=5.279 msec
PING_MBULK: 124999.99 requests per second, p50=3.783 msec

~/Coding/ito try_uring_v2 *10 !2 ❯ valkey-benchmark -p 8888 -t PING -q -n 1000 -c 1000
WARNING: Could not fetch server CONFIG
PING_INLINE: 90909.09 requests per second, p50=5.335 msec
PING_MBULK: 124999.99 requests per second, p50=3.959 msec
*/
