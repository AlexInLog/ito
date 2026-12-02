#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/redirect_error.hpp>
#include <asio/use_awaitable.hpp>
#include <ito/assert.hpp>
#include <ito/coro.hpp>
#include <ito/io/tcp/uring.hpp>
#include <ito/loop.hpp>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>
// #include <arpa/inet.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <exception>
#include <iostream>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace
{
    constexpr std::string_view ping_reply = "+PONG\r\n";

    void announce_port(unsigned port)
    {
        std::cout << "listening " << port << std::endl;
    }

    void listen_tcp(int fd, bool loopback)
    {
        sockaddr_in address{};
        address.sin_family      = AF_INET;
        address.sin_port        = htons(loopback ? 0 : 8888);
        address.sin_addr.s_addr = loopback ? htonl(INADDR_LOOPBACK) : INADDR_ANY;
        ITO_ENSURE(bind(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address)) >= 0); // NOLINT
        ITO_ENSURE(listen(fd, SOMAXCONN) >= 0);
        if (loopback)
        {
            socklen_t size = sizeof(address);
            ITO_ENSURE(getsockname(fd, reinterpret_cast<sockaddr*>(&address), &size) >= 0); // NOLINT
            announce_port(ntohs(address.sin_port));
        }
    }

    template<auto Prepare>
    auto message_io(ito::io::tcp::uring_driver& tcp, int fd, iovec buffer, unsigned flags)
    {
        return tcp.prepare_awaitable([fd, buffer, flags, message = msghdr{}](io_uring_sqe& sqe) mutable noexcept {
            // Set the pointer after the awaitable has reached its final address.
            message.msg_iov    = &buffer;
            message.msg_iovlen = 1;
            Prepare(&sqe, fd, &message, flags);
        });
    }

    template<bool UseMessage>
    auto receive(ito::io::tcp::uring_driver& tcp, int fd, void* data, std::size_t size)
    {
        if constexpr (UseMessage)
            return message_io<io_uring_prep_recvmsg>(tcp, fd, {.iov_base = data, .iov_len = size}, 0);
        else
            return tcp.recv(fd, data, size);
    }

    template<bool UseMessage>
    auto send_reply(ito::io::tcp::uring_driver& tcp, int fd, std::string_view bytes)
    {
        if constexpr (UseMessage)
        {
            // sendmsg reads the buffer through iovec's non-const pointer.
            auto* data = const_cast<char*>(bytes.data()); // NOLINT(cppcoreguidelines-pro-type-const-cast)
            return message_io<io_uring_prep_sendmsg>(tcp, fd, {.iov_base = data, .iov_len = bytes.size()}, MSG_NOSIGNAL);
        }
        else
            return tcp.send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
    }
} // namespace

int raw_tcp(bool loopback)
{
    auto socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    ITO_ENSURE(socket_fd >= 0);

    listen_tcp(socket_fd, loopback);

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

                auto remaining = ping_reply;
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


template<bool UseMessage = false>
ito::coro<void> coro_tcp(
    bool                                  loopback,
    bool                                  report_stats,
    ito::io::tcp::uring_driver::wait_mode mode,
    std::size_t*                          extra_wait_hints,
    ito::io::tcp::uring_driver::cq_mode   cq
)
{
    ito::io::tcp::uring_driver::pump_stats stats{};
    ito::io::tcp::uring_driver             tcp{4096, report_stats ? &stats : nullptr, mode, cq};
    std::size_t                            active_clients{};

    auto socket_fd = socket(AF_INET, SOCK_STREAM, 0);
    ITO_ENSURE(socket_fd >= 0);

    listen_tcp(socket_fd, loopback);

    std::vector<ito::task<void>> tasks{};

    while (true)
    {
        sockaddr_in client{};
        socklen_t   client_size = sizeof(client);

        auto client_socket = co_await tcp.accept(socket_fd, reinterpret_cast<sockaddr*>(&client), &client_size); // NOLINT
        ITO_ENSURE(client_socket >= 0);

        if (report_stats && active_clients++ == 0)
        {
            stats = {};
            if (extra_wait_hints)
                *extra_wait_hints = 0;
        }

        tasks.push_back(
            ito::loop::current().create_task(
                [](ito::io::tcp::uring_driver&             tcp,
                   int                                     client_socket,
                   ito::io::tcp::uring_driver::pump_stats* stats,
                   std::size_t&                            active_clients,
                   const std::size_t*                      extra_wait_hints) -> ito::coro<void> {
                    std::array<char, 100> buf{};
                    // std::cout << client_socket << " New connect\n";

                    while (true)
                    {
                        auto n = co_await receive<UseMessage>(tcp, client_socket, buf.data(), buf.size());
                        if (n <= 0)
                            break;
                        // std::cout << client_socket << " Get " << std::string_view{buf.data(), static_cast<size_t>(n)} << "\n";

                        auto remaining = ping_reply;
                        while (!remaining.empty())
                        {
                            const auto written = co_await send_reply<UseMessage>(tcp, client_socket, remaining);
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
                    if (stats && --active_clients == 0)
                    {
                        std::cerr << "io_uring pump: passes=" << stats->passes << " empty=" << stats->empty_passes
                                  << " cqes=" << stats->completions << " wait_calls=" << stats->wait_calls
                                  << " cq_ready_at_wait=" << stats->cq_ready_at_wait;
                        if (extra_wait_hints)
                            std::cerr << " extra_wait_hints=" << *extra_wait_hints;
                        std::cerr << '\n';
                    }
                }(tcp, client_socket, report_stats ? &stats : nullptr, active_clients, extra_wait_hints)
            )
        );
    }

    close(socket_fd);
}

asio::awaitable<void> asio_connection(asio::ip::tcp::socket socket)
{
    std::array<char, 100> buf{};
    asio::error_code      error;
    const auto            use_result = asio::redirect_error(asio::use_awaitable, error);

    while (true)
    {
        const auto received = co_await socket.async_receive(asio::buffer(buf), use_result);
        if (error || received == 0)
            co_return;

        auto remaining = ping_reply;
        while (!remaining.empty())
        {
            const auto written = co_await socket.async_send(asio::buffer(remaining.data(), remaining.size()), MSG_NOSIGNAL, use_result);
            if (error == asio::error::interrupted)
                continue;
            if (error || written == 0)
                co_return;
            remaining.remove_prefix(written);
        }
    }
}

asio::awaitable<void> asio_tcp(bool loopback)
{
    const auto              executor = co_await asio::this_coro::executor;
    asio::ip::tcp::acceptor acceptor{executor};
    acceptor.open(asio::ip::tcp::v4());
    if (loopback)
        acceptor.bind({asio::ip::address_v4::loopback(), 0});
    else
        acceptor.bind({asio::ip::tcp::v4(), 8888});
    acceptor.listen(SOMAXCONN);
    if (loopback)
        announce_port(acceptor.local_endpoint().port());

    while (true)
    {
        auto socket = co_await acceptor.async_accept(asio::use_awaitable);
        asio::co_spawn(executor, asio_connection(std::move(socket)), asio::detached);
    }
}

int main(int argc, char** argv)
{
    const std::string_view server        = argc >= 2 ? argv[1] : "ito";
    const bool             loopback      = argc == 3 && std::string_view{argv[2]} == "--loopback";
    const bool             cq_first      = server == "ito-cq-first" || server == "ito-cq-first-stats";
    const bool             fifo          = server == "ito-fifo";
    const bool             combined_peek = server == "ito-combined-peek";
    const bool             combined      = fifo || combined_peek || server == "ito-combined" || server == "ito-combined-stats";
    const bool             drain_first   = server == "ito-drain-first" || server == "ito-drain-first-stats";
    const bool             peek          = fifo || combined_peek || server == "ito-peek" || server == "ito-split-peek";
    const bool             split         = combined || server == "ito-split" || server == "ito-split-stats" || server == "ito-split-peek";
    const bool             use_message   = combined || server == "ito-msg";
    const bool             late          = combined || server == "ito-late" || server == "ito-late-stats";
    const bool             report_stats  = server == "ito-stats" || server == "ito-cq-first-stats" || server == "ito-split-stats"
                                        || server == "ito-late-stats" || server == "ito-combined-stats" || server == "ito-drain-first-stats";
    if ((argc > 2 && !loopback)
        || (!cq_first && !split && !drain_first && !peek && !use_message && !late && !report_stats && server != "ito"
            && server != "ito-poll" && server != "asio" && server != "raw"))
    {
        std::cerr << "Usage: " << argv[0]
                  << " [ito|ito-stats|ito-cq-first|ito-cq-first-stats|ito-split|ito-split-stats|ito-msg"
                     "|ito-late|ito-late-stats|ito-combined|ito-combined-stats|ito-drain-first|ito-drain-first-stats"
                     "|ito-peek|ito-split-peek|ito-combined-peek|ito-fifo|ito-poll|asio|raw] [--loopback]\n";
        return 2;
    }

    if (!loopback)
        std::cout << "using " << server << "\n";

    if (server == "asio")
    {
        asio::io_context context{1};
        asio::co_spawn(context, asio_tcp(loopback), [](std::exception_ptr error) {
            if (error)
                std::rethrow_exception(error);
        });
        context.run();
    }
    else if (server == "raw")
        return raw_tcp(loopback);
    else
    {
        using ito::io::tcp::uring_driver;
        auto mode = uring_driver::wait_mode::when_idle;
        if (cq_first)
            mode = uring_driver::wait_mode::cq_first;
        else if (drain_first)
            mode = uring_driver::wait_mode::drain_first;
        else if (split)
            mode = uring_driver::wait_mode::split;
        else if (server == "ito-poll")
            mode = uring_driver::wait_mode::poll;
        std::size_t extra_wait_hints{};
        auto*       stats_counter = late && report_stats ? &extra_wait_hints : nullptr;
        ito::loop   loop;
        if (fifo)
            ito::details::loop_internals::dispatch_fifo(loop);
        else if (late)
            ito::details::loop_internals::check_wait_at_dispatch(loop, stats_counter);

        const auto cq = peek ? uring_driver::cq_mode::peek_each : uring_driver::cq_mode::snapshot;
        if (use_message)
            loop.run_until_complete(coro_tcp<true>(loopback, report_stats, mode, stats_counter, cq));
        else
            loop.run_until_complete(coro_tcp(loopback, report_stats, mode, stats_counter, cq));
    }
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
