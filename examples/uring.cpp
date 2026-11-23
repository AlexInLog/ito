#include "ito/async/sleep.hpp"

#include <ito/loop.hpp>
#include <ito/net/io_uring.hpp>
#include <unistd.h>

#include <chrono>
#include <cstdint>
#include <iostream>

int main()
{
    ito::loop loop{};
    loop.run_until_complete([]() -> ito::coro<void> {
        ito::net::io_uring::io_scheduler io{};
        int                              fd = socket(AF_INET, SOCK_STREAM, 0);
        ITO_ENSURE(fd >= 0);

        int val = 1;
        ITO_ENSURE(setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &val, sizeof(val)) == 0);

        uint16_t port = 8080;

        sockaddr_in addr{};
        addr.sin_family      = AF_INET;
        addr.sin_port        = htons(port);
        addr.sin_addr.s_addr = htons(INADDR_ANY);
        ITO_ENSURE(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)

        ITO_ENSURE(listen(fd, SOMAXCONN) == 0);

        std::cout << "Server is listening on " << port << " port\n";
        std::vector<ito::task<void>> tasks{};
        while (true)
        {
            socklen_t len          = sizeof(addr);
            auto      addr_ptr     = reinterpret_cast<sockaddr*>(&addr); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
            int       connected_fd = co_await io.accept(fd, addr_ptr, &len);
            ITO_ENSURE(connected_fd >= 0);

            tasks.push_back(ito::loop::current().create_task([](int connected_fd) -> ito::coro<void> {
                std::cout << "New connected fd " << connected_fd << "\n";

                for (size_t i = 0; i < 5; ++i)
                {
                    std::cout << ">>> ping fd" << connected_fd << "\n";
                    co_await ito::async::sleep_for(std::chrono::seconds{1});
                }

                close(connected_fd);
                std::cout << "Close fd" << connected_fd << "\n";
                co_return;
            }(connected_fd)));
        }

        close(fd);
        co_return;
    }());
}
