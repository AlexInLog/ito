#include "asio_server.hpp"

#include <arpa/inet.h>
#include <ito/io/epoll.hpp>
#include <netinet/tcp.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <future>
#include <iomanip>
#include <iostream>
#include <limits>
#include <list>
#include <optional>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    using clock_type = std::chrono::steady_clock;
    using namespace std::chrono_literals;

    [[noreturn]] void socket_error(const char* operation)
    {
        throw std::system_error(errno, std::generic_category(), operation);
    }

    class socket_fd
    {
    public:
        explicit socket_fd(int fd)
            : m_fd{fd}
        {
        }

        socket_fd(socket_fd&& other) noexcept
            : m_fd{std::exchange(other.m_fd, -1)}
        {
        }

        ~socket_fd()
        {
            if (m_fd >= 0)
                close(m_fd);
        }

        int get() const { return m_fd; }

    private:
        int m_fd;
    };

    socket_fd make_socket(int flags = 0)
    {
        const auto fd = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | flags, 0);
        if (fd < 0)
            socket_error("socket");
        return socket_fd{fd};
    }

    void set_no_delay(int fd)
    {
        const int enabled = 1;
        if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) < 0)
            socket_error("TCP_NODELAY");
    }

    void set_client_timeout(int fd)
    {
        const timeval timeout{.tv_sec = 5, .tv_usec = 0};
        if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) < 0
            || setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout)) < 0)
            socket_error("socket timeout");
    }

    sockaddr_in address(const char* host, int port)
    {
        sockaddr_in result{};
        result.sin_family = AF_INET;
        result.sin_port   = htons(static_cast<unsigned short>(port));
        if (inet_pton(AF_INET, host, &result.sin_addr) != 1)
            throw std::runtime_error("expected a numeric IPv4 address");
        return result;
    }

    std::size_t receive(int fd, std::span<char> bytes)
    {
        ssize_t count;
        do
        {
            count = recv(fd, bytes.data(), bytes.size(), 0);
        } while (count < 0 && errno == EINTR);
        if (count < 0)
            socket_error("recv");
        return static_cast<std::size_t>(count);
    }

    void send_all(int fd, std::span<const char> bytes)
    {
        while (!bytes.empty())
        {
            const auto count = send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL);
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0)
                socket_error("send");
            if (count == 0)
                throw std::runtime_error("send made no progress");
            bytes = bytes.subspan(static_cast<std::size_t>(count));
        }
    }

    void serve(socket_fd peer)
    {
        try
        {
            set_no_delay(peer.get());
            std::array<char, 4096> buffer;
            while (const auto count = receive(peer.get(), buffer)) send_all(peer.get(), std::span{buffer}.first(count));
        }
        catch (const std::exception& error)
        {
            std::cerr << "echo connection failed: " << error.what() << '\n';
        }
    }

    void announce_port(int fd)
    {
        sockaddr_in local{};
        socklen_t   length = sizeof(local);
        if (getsockname(fd, reinterpret_cast<sockaddr*>(&local), &length) < 0)
            socket_error("getsockname");
        std::cout << ntohs(local.sin_port) << std::endl;
    }

    socket_fd listen_on(int port, int flags = 0)
    {
        auto      listener = make_socket(flags);
        const int enabled  = 1;
        if (setsockopt(listener.get(), SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled)) < 0)
            socket_error("SO_REUSEADDR");
        auto  local    = address("127.0.0.1", port);
        auto* endpoint = reinterpret_cast<sockaddr*>(&local);
        if (bind(listener.get(), endpoint, sizeof(local)) < 0)
            socket_error("bind");
        if (listen(listener.get(), SOMAXCONN) < 0)
            socket_error("listen");
        announce_port(listener.get());
        return listener;
    }

    void run_server(int port)
    {
        const auto listener = listen_on(port);
        for (;;)
        {
            const auto fd = accept4(listener.get(), nullptr, nullptr, SOCK_CLOEXEC);
            if (fd < 0 && errno == EINTR)
                continue;
            if (fd < 0)
                socket_error("accept");
            std::thread{serve, socket_fd{fd}}.detach();
        }
    }

    void watch(int poller, int operation, int fd, std::uint32_t events)
    {
        epoll_event event{.events = events, .data = {.fd = fd}};
        if (epoll_ctl(poller, operation, fd, &event) < 0)
            socket_error("epoll_ctl");
    }

    struct echo_peer
    {
        socket_fd              socket;
        std::array<char, 4096> buffer;
        std::size_t            sent = 0;
        std::size_t            size = 0;
    };

    bool echo_ready(echo_peer& peer, int poller)
    {
        const auto fd               = peer.socket.get();
        const bool waiting_to_write = peer.sent < peer.size;
        if (!waiting_to_write)
        {
            const auto received = recv(fd, peer.buffer.data(), peer.buffer.size(), 0);
            if (received <= 0)
                return received < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR);
            peer.sent = 0;
            peer.size = static_cast<std::size_t>(received);
        }

        while (peer.sent < peer.size)
        {
            const auto written = send(fd, peer.buffer.data() + peer.sent, peer.size - peer.sent, MSG_NOSIGNAL);
            if (written < 0 && errno == EINTR)
                continue;
            if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            {
                if (!waiting_to_write)
                    watch(poller, EPOLL_CTL_MOD, fd, EPOLLOUT);
                return true;
            }
            if (written <= 0)
                return false;
            peer.sent += static_cast<std::size_t>(written);
        }
        if (waiting_to_write)
            watch(poller, EPOLL_CTL_MOD, fd, EPOLLIN);
        return true;
    }

    void run_epoll_server(int port)
    {
        const socket_fd poller{epoll_create1(EPOLL_CLOEXEC)};
        if (poller.get() < 0)
            socket_error("epoll_create1");
        const auto listener = listen_on(port, SOCK_NONBLOCK);
        watch(poller.get(), EPOLL_CTL_ADD, listener.get(), EPOLLIN);

        std::unordered_map<int, echo_peer> peers;
        std::array<epoll_event, 64>        events;
        for (;;)
        {
            const auto count = epoll_wait(poller.get(), events.data(), static_cast<int>(events.size()), -1);
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0)
                socket_error("epoll_wait");

            for (const auto& event : std::span{events}.first(static_cast<std::size_t>(count)))
            {
                const auto fd = event.data.fd;
                if (fd == listener.get())
                {
                    const auto accepted = accept4(fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC);
                    if (accepted < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED))
                        continue;
                    if (accepted < 0)
                        socket_error("accept");
                    socket_fd peer{accepted};
                    set_no_delay(accepted);
                    peers.emplace(accepted, echo_peer{.socket = std::move(peer), .buffer = {}});
                    watch(poller.get(), EPOLL_CTL_ADD, accepted, EPOLLIN);
                }
                else if (const auto peer = peers.find(fd); peer != peers.end())
                {
                    if ((event.events & (EPOLLERR | EPOLLHUP)) != 0 || !echo_ready(peer->second, poller.get()))
                        peers.erase(peer);
                }
            }
        }
    }

    struct ito_connection
    {
        std::optional<ito::task<void>>         task;
        std::optional<ito::scheduled_callback> cleanup;
    };

    ito::coro<> serve_ito_peer(
        ito::io::epoll_driver&              driver,
        ito::io::epoll_driver::descriptor   accepted,
        std::list<ito_connection>&          connections,
        std::list<ito_connection>::iterator connection
    )
    {
        try
        {
            ito::io::epoll_driver::socket peer{driver, std::move(accepted)};
            set_no_delay(peer.native_handle());
            std::array<char, 4096> buffer;
            while (const auto count = co_await peer.recv(buffer))
            {
                std::span<const char> remaining = std::span{buffer}.first(static_cast<std::size_t>(count));
                while (!remaining.empty())
                {
                    const auto sent = co_await peer.send(remaining);
                    if (sent == 0)
                        throw std::runtime_error("send made no progress");
                    remaining = remaining.subspan(static_cast<std::size_t>(sent));
                }
            }
        }
        catch (const std::exception& error)
        {
            std::cerr << "ito echo connection failed: " << error.what() << '\n';
        }
        // Defer erasing the entry until its coroutine has returned.
        connection->cleanup.emplace(ito::loop::current().schedule([&connections, connection]() noexcept {
            connections.erase(connection);
        }));
    }

    ito::coro<> run_ito_epoll_server(int port)
    {
        ito::io::epoll_driver         driver;
        ito::io::epoll_driver::socket listener{driver, driver.bind("127.0.0.1", static_cast<std::uint16_t>(port))};
        announce_port(listener.native_handle());

        std::list<ito_connection> connections;
        for (;;)
        {
            auto       accepted   = co_await listener.accept(nullptr, nullptr);
            const auto connection = connections.emplace(connections.end());
            connection->task.emplace(
                ito::loop::current().create_task(serve_ito_peer(driver, std::move(accepted), connections, connection))
            );
        }
    }

    socket_fd connect_to(const sockaddr_in& remote)
    {
        auto peer = make_socket();
        set_no_delay(peer.get());
        set_client_timeout(peer.get());
        if (connect(peer.get(), reinterpret_cast<const sockaddr*>(&remote), sizeof(remote)) < 0)
            socket_error("connect");
        return peer;
    }

    void round_trip(int fd, const std::vector<char>& request, std::vector<char>& response)
    {
        send_all(fd, request);
        std::span<char> remaining{response};
        while (!remaining.empty())
        {
            const auto count = receive(fd, remaining);
            if (count == 0)
                throw std::runtime_error("server closed before completing echo");
            remaining = remaining.subspan(count);
        }
        if (response != request)
            throw std::runtime_error("echo content mismatch");
    }

    struct worker_result
    {
        std::vector<std::int64_t> latency_ns;
        std::exception_ptr        error;
    };

    void run_worker(
        int                                               fd,
        int                                               size,
        std::chrono::seconds                              duration,
        const std::shared_future<clock_type::time_point>& start_signal,
        worker_result&                                    result
    )
    {
        try
        {
            const auto        start = start_signal.get();
            const auto        end   = start + duration;
            std::vector<char> request(static_cast<std::size_t>(size));
            std::vector<char> response(request.size());
            for (std::size_t i = 0; i < request.size(); ++i) request[i] = static_cast<char>(i % 251);

            for (auto sent = clock_type::now(); sent < end; sent = clock_type::now())
            {
                request.front() = static_cast<char>(static_cast<unsigned char>(request.front()) + 1U);
                round_trip(fd, request, response);
                const auto received = clock_type::now();
                if (sent >= start && received <= end)
                    result.latency_ns.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(received - sent).count());
            }
        }
        catch (...)
        {
            result.error = std::current_exception();
        }
    }

    std::int64_t process_cpu_ticks(int pid)
    {
        std::ifstream stat{"/proc/" + std::to_string(pid) + "/stat"};
        std::string   line;
        std::getline(stat, line);
        const auto name_end = line.rfind(')');
        if (name_end == std::string::npos)
            throw std::runtime_error("cannot read server CPU time");

        std::istringstream fields{line.substr(name_end + 1)};
        std::string        ignored;
        for (int field = 3; field < 14; ++field) fields >> ignored;
        std::int64_t user   = 0;
        std::int64_t kernel = 0;
        if (!(fields >> user >> kernel))
            throw std::runtime_error("cannot parse server CPU time");
        return user + kernel;
    }

    void run_client(const sockaddr_in& remote, int connections, int size, std::chrono::seconds duration, std::optional<int> server_pid)
    {
        std::vector<socket_fd> peers;
        for (int i = 0; i < connections; ++i) peers.push_back(connect_to(remote));

        std::vector<worker_result>           results(peers.size());
        std::vector<std::jthread>            workers;
        std::promise<clock_type::time_point> start_signal;
        const auto                           start_future = start_signal.get_future().share();
        workers.reserve(peers.size());
        for (std::size_t i = 0; i < peers.size(); ++i)
            workers.emplace_back(run_worker, peers[i].get(), size, duration, start_future, std::ref(results[i]));

        const auto start = clock_type::now() + 1s;
        start_signal.set_value(start);
        std::int64_t cpu_ticks = 0;
        if (server_pid)
        {
            std::this_thread::sleep_until(start);
            const auto before = process_cpu_ticks(*server_pid);
            std::this_thread::sleep_until(start + duration);
            cpu_ticks = process_cpu_ticks(*server_pid) - before;
        }
        for (auto& worker : workers) worker.join();

        auto samples = std::move(results.front().latency_ns);
        for (const auto& result : results)
        {
            if (result.error)
                std::rethrow_exception(result.error);
        }
        for (std::size_t i = 1; i < results.size(); ++i)
            samples.insert(samples.end(), results[i].latency_ns.begin(), results[i].latency_ns.end());
        if (samples.empty())
            throw std::runtime_error("no echoes completed within the measurement interval");
        std::sort(samples.begin(), samples.end());

        const auto percentile_us = [&samples](std::size_t percentile) {
            const auto rank = (samples.size() * percentile + 99) / 100;
            return static_cast<double>(samples[rank - 1]) / 1000.0;
        };
        const auto count = static_cast<double>(samples.size());
        std::cout << std::fixed << std::setprecision(2) << "connections=" << connections << " payload_bytes=" << size
                  << " seconds=" << duration.count() << " echoes=" << samples.size()
                  << " echoes/s=" << count / std::chrono::duration<double>{duration}.count() << " p50_us=" << percentile_us(50)
                  << " p99_us=" << percentile_us(99);
        if (server_pid)
            std::cout << " server_cpu_us/echo=" << static_cast<double>(cpu_ticks) * 1e6 / static_cast<double>(sysconf(_SC_CLK_TCK)) / count;
        std::cout << '\n';
    }

    int number(std::string_view input, int min, int max)
    {
        int         value;
        const auto* end          = input.data() + input.size();
        const auto [next, error] = std::from_chars(input.data(), end, value);
        if (error != std::errc{} || next != end || value < min || value > max)
            throw std::runtime_error("numeric argument out of range: " + std::string{input});
        return value;
    }
} // namespace

int main(int argc, char** argv)
{
    try
    {
        if (argc == 3 && std::string_view{argv[1]} == "server")
        {
            run_server(number(argv[2], 0, 65535));
            return EXIT_SUCCESS;
        }
        if (argc == 3 && std::string_view{argv[1]} == "server-epoll")
        {
            run_epoll_server(number(argv[2], 0, 65535));
            return EXIT_SUCCESS;
        }
        if (argc == 3 && std::string_view{argv[1]} == "server-asio")
        {
            run_asio_server(number(argv[2], 0, 65535));
            return EXIT_SUCCESS;
        }
        if (argc == 3 && std::string_view{argv[1]} == "server-ito-epoll")
        {
            ito::loop loop;
            loop.run_until_complete(run_ito_epoll_server(number(argv[2], 0, 65535)));
            return EXIT_SUCCESS;
        }
        if ((argc == 7 || argc == 8) && std::string_view{argv[1]} == "client")
        {
            const auto remote = address(argv[2], number(argv[3], 1, 65535));
            const auto pid    = argc == 8 ? std::optional{number(argv[7], 1, std::numeric_limits<int>::max())} : std::nullopt;
            run_client(remote, number(argv[4], 1, 1024), number(argv[5], 1, 4096), std::chrono::seconds{number(argv[6], 1, 3600)}, pid);
            return EXIT_SUCCESS;
        }
        std::cerr << "Usage: " << argv[0] << " server PORT\n"
                  << "       " << argv[0] << " server-epoll PORT\n"
                  << "       " << argv[0] << " server-asio PORT\n"
                  << "       " << argv[0] << " server-ito-epoll PORT\n"
                  << "       " << argv[0] << " client IPV4 PORT CONNECTIONS PAYLOAD_BYTES SECONDS [SERVER_PID]\n";
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
    }
    return EXIT_FAILURE;
}


// ORIGINAL
// Saturation | 128 connections | 64 B
// Server               Echoes/s   p99 RTT us  CPU us/echo
// Blocking              222,757     1,190.22         3.19
// Raw epoll             344,142       488.14         1.72
// ito epoll             328,391       514.59         1.83
// Asio epoll            297,954       576.36         2.12
//
// Fixed load | 256 open | 16 active | 1000 req/s | burst 1 | 64 B
// Server              On time    Missed     p99 us  p99 send us    CPU %  Threads   RSS MiB   VSZ MiB
// Blocking             10,000         0   1,091.00     1,053.15      0.4      257      7.20   4104.81
// Raw epoll            10,000         0   1,080.98     1,054.15      0.4        1      5.10      8.71
// ito epoll            10,000         0   1,082.10     1,053.35     99.7        1      5.17      8.84
// Asio epoll           10,000         0   1,082.09     1,035.77      0.5        1      5.56      9.10
// ~/Coding/ito try_epoll *10 !5 ❯ git status
//
//
// AFTER BLOCK WAIT
//
// python3 benchmarks/tcp/compare.py build/bin/ito_tcp_bench --server-cpu 0 --client-cpu 1,2,3      23:22:45
// Server CPU 0 | client CPUs 1,2,3 | 10 s per run
//
// Saturation | 128 connections | 64 B
// Server               Echoes/s   p99 RTT us  CPU us/echo
// Blocking              206,877     1,266.51         3.46
// Raw epoll             288,323       526.66         2.08
// ito epoll             257,017       779.88         2.27
// Asio epoll            258,457       593.98         2.49
//
// Fixed load | 256 open | 16 active | 1000 req/s | burst 1 | 64 B
// Server              On time    Missed     p99 us  p99 send us    CPU %  Threads   RSS MiB   VSZ MiB
// Blocking             10,000         0   1,094.33     1,058.24      0.4      257      7.27   4104.81
// Raw epoll            10,000         0   1,068.74     1,034.95      0.3        1      5.10      8.71
// ito epoll            10,000         0   1,084.39     1,057.64      0.3        1      5.15      8.84
// Asio epoll           10,000         0   1,091.71     1,056.86      0.5        1      5.56      9.10
//
//
// CHECK FOR AVAILABLE
// Saturation | 128 connections | 64 B
// Server               Echoes/s   p99 RTT us  CPU us/echo
// Blocking              204,616     1,198.34         3.51
// Raw epoll             280,936       475.13         2.17
// ito epoll             268,755       492.48         2.27
// Asio epoll            246,138       543.35         2.64
//
// Fixed load | 256 open | 16 active | 1000 req/s | burst 1 | 64 B
// Server              On time    Missed     p99 us  p99 send us    CPU %  Threads   RSS MiB   VSZ MiB
// Blocking             10,000         0   1,070.49     1,035.99      0.3      257      7.30   4104.81
// Raw epoll             9,999         1   1,080.14     1,052.71      0.2        1      5.07      8.71
// ito epoll            10,000         0   1,077.24     1,043.35      0.3        1      5.16      8.84
// Asio epoll           10,000         0   1,086.41     1,056.85      0.3        1      5.55      9.10
