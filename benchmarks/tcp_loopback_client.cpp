#include <arpa/inet.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <fstream>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace
{
    using clock_type                        = std::chrono::steady_clock;
    constexpr std::string_view reply        = "+PONG\r\n";
    constexpr std::size_t      latency_bins = 1'000'001;

    int checked(int result, const char* operation)
    {
        if (result < 0)
            throw std::system_error(errno, std::generic_category(), operation);
        return result;
    }

    class descriptor
    {
    public:
        explicit descriptor(int fd) noexcept
            : m_fd{fd}
        {
        }
        descriptor(const descriptor&)            = delete;
        descriptor& operator=(const descriptor&) = delete;
        descriptor(descriptor&& other) noexcept
            : m_fd{other.m_fd}
        {
            other.m_fd = -1;
        }
        ~descriptor()
        {
            if (m_fd >= 0)
                close(m_fd);
        }
        int get() const noexcept { return m_fd; }

    private:
        int m_fd;
    };

    struct connection
    {
        descriptor                     fd;
        std::array<char, reply.size()> response{};
        std::size_t                    received{};
        clock_type::time_point         sent_at{};
        bool                           sampled{};
    };

    struct measurement
    {
        std::vector<std::uint64_t> latency = std::vector<std::uint64_t>(latency_bins);
        std::uint64_t              replies{};
        std::uint64_t              samples{};

        void record(clock_type::duration elapsed)
        {
            const auto us  = std::chrono::ceil<std::chrono::microseconds>(elapsed).count();
            const auto bin = static_cast<std::size_t>(us);
            ++latency[bin < latency.size() ? bin : latency.size() - 1];
            ++samples;
        }

        std::size_t p99() const
        {
            const auto    rank = samples - samples / 100;
            std::uint64_t cumulative{};
            for (std::size_t bin = 0; bin < latency.size(); ++bin)
            {
                cumulative += latency[bin];
                if (cumulative >= rank)
                    return bin;
            }
            throw std::runtime_error("latency histogram is incomplete");
        }
    };

    int positive_int(std::string_view arg)
    {
        int value{};
        const auto [end, error] = std::from_chars(arg.data(), arg.data() + arg.size(), value);
        if (error != std::errc{} || end != arg.data() + arg.size() || value <= 0)
            throw std::runtime_error("expected a positive integer");
        return value;
    }

    std::uint64_t cpu_ticks(int pid)
    {
        std::ifstream file{"/proc/" + std::to_string(pid) + "/stat"};
        std::string   line;
        std::getline(file, line);
        const auto name_end = line.rfind(')');
        if (name_end == std::string::npos)
            throw std::runtime_error("cannot read server CPU counters");

        // The executable name can contain spaces or parentheses. Field 3 follows its final ')'.
        std::istringstream fields{line.substr(name_end + 1)};
        std::string        ignored;
        for (int field = 3; field < 14; ++field) fields >> ignored;
        std::uint64_t user{}, system{};
        if (!(fields >> user >> system))
            throw std::runtime_error("cannot parse server CPU counters");
        return user + system;
    }

    void send_request(connection& client)
    {
        constexpr char request = 'p';
        ssize_t        sent;
        do
        {
            sent = send(client.fd.get(), &request, 1, MSG_DONTWAIT | MSG_NOSIGNAL);
        } while (sent < 0 && errno == EINTR);
        if (sent != 1)
            throw std::system_error(sent < 0 ? errno : EIO, std::generic_category(), "send request");
    }

    bool receive_reply(connection& client)
    {
        const auto bytes =
            recv(client.fd.get(), client.response.data() + client.received, client.response.size() - client.received, MSG_DONTWAIT);
        if (bytes < 0 && (errno == EAGAIN || errno == EINTR))
            return false;
        if (bytes < 0)
            throw std::system_error(errno, std::generic_category(), "receive reply");
        if (bytes == 0)
            throw std::runtime_error("server closed a connection while a request was outstanding");
        client.received += static_cast<std::size_t>(bytes);
        if (client.received != client.response.size())
            return false;

        if (std::string_view{client.response.data(), client.response.size()} != reply)
            throw std::runtime_error("server returned an invalid reply");
        client.received = 0;
        return true;
    }

    void run_phase(int epoll, std::vector<connection>& clients, clock_type::time_point deadline, measurement* result)
    {
        std::array<epoll_event, 128> events{};
        for (auto now = clock_type::now(); now < deadline; now = clock_type::now())
        {
            const auto timeout = std::chrono::ceil<std::chrono::milliseconds>(deadline - now).count();
            const int  count   = epoll_wait(epoll, events.data(), static_cast<int>(events.size()), static_cast<int>(timeout));
            if (count < 0 && errno == EINTR)
                continue;
            checked(count, "epoll_wait");
            for (int i = 0; i < count; ++i)
            {
                auto& client = clients[events[static_cast<std::size_t>(i)].data.u32];
                if (!receive_reply(client))
                    continue;

                if (result)
                {
                    const auto completed_at = clock_type::now();
                    if (completed_at >= deadline)
                        return;
                    ++result->replies;
                    if (client.sampled)
                        result->record(completed_at - client.sent_at);
                    client.sampled = true;
                    client.sent_at = completed_at;
                }
                send_request(client);
            }
        }
    }
} // namespace

int main(int argc, char** argv)
{
    if (argc != 6)
    {
        std::cerr << "Usage: " << argv[0] << " <port> <connections> <warmup-ms> <measure-ms> <server-pid>\n";
        return 2;
    }

    try
    {
        const int  port        = positive_int(argv[1]);
        const int  connections = positive_int(argv[2]);
        const auto warmup      = std::chrono::milliseconds{positive_int(argv[3])};
        const auto duration    = std::chrono::milliseconds{positive_int(argv[4])};
        const int  pid         = positive_int(argv[5]);
        if (port > 65535)
            throw std::runtime_error("port is outside the TCP port range");

        const descriptor        epoll{checked(epoll_create1(EPOLL_CLOEXEC), "epoll_create1")};
        std::vector<connection> clients;
        clients.reserve(static_cast<std::size_t>(connections));

        sockaddr_in address{};
        address.sin_family      = AF_INET;
        address.sin_port        = htons(static_cast<std::uint16_t>(port));
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        for (int i = 0; i < connections; ++i)
        {
            descriptor socket{checked(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0), "socket")};
            checked(connect(socket.get(), reinterpret_cast<const sockaddr*>(&address), sizeof(address)), "connect"); // NOLINT
            epoll_event event{};
            event.events   = EPOLLIN;
            event.data.u32 = static_cast<std::uint32_t>(i);
            checked(epoll_ctl(epoll.get(), EPOLL_CTL_ADD, socket.get(), &event), "epoll_ctl");
            clients.push_back(connection{.fd = std::move(socket)});
        }

        measurement result;
        for (auto& client : clients) send_request(client);
        run_phase(epoll.get(), clients, clock_type::now() + warmup, nullptr);

        const long ticks_per_second = sysconf(_SC_CLK_TCK);
        if (ticks_per_second <= 0)
            throw std::runtime_error("cannot read Linux CPU clock resolution");
        const auto server_start = cpu_ticks(pid);
        const auto client_start = std::clock();
        run_phase(epoll.get(), clients, clock_type::now() + duration, &result);
        const auto client_end = std::clock();
        const auto server_end = cpu_ticks(pid);
        if (result.samples == 0)
            throw std::runtime_error("measurement produced no latency samples");
        for (const auto& client : clients)
        {
            if (!client.sampled)
                throw std::runtime_error("a connection completed no requests during measurement");
        }

        const double replies    = static_cast<double>(result.replies);
        const double seconds    = std::chrono::duration<double>(duration).count();
        const double server_cpu = static_cast<double>(server_end - server_start) / static_cast<double>(ticks_per_second);
        const double client_cpu = static_cast<double>(client_end - client_start) / CLOCKS_PER_SEC;
        std::cout << replies / seconds << ' ' << result.p99() << ' ' << server_cpu * 1e6 / replies << ' ' << client_cpu * 100.0 / seconds
                  << '\n';
    }
    catch (const std::exception& error)
    {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
