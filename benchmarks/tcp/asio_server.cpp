#include "asio_server.hpp"

#include <asio/awaitable.hpp>
#include <asio/co_spawn.hpp>
#include <asio/detached.hpp>
#include <asio/io_context.hpp>
#include <asio/ip/tcp.hpp>
#include <asio/redirect_error.hpp>
#include <asio/use_awaitable.hpp>
#include <asio/write.hpp>

#include <array>
#include <exception>
#include <iostream>
#include <utility>

namespace
{
    using asio::use_awaitable;
    using asio::ip::tcp;

    asio::awaitable<void> echo(tcp::socket peer)
    {
        std::array<char, 4096> buffer;
        asio::error_code       error;
        for (;;)
        {
            const auto size = co_await peer.async_read_some(asio::buffer(buffer), asio::redirect_error(use_awaitable, error));
            if (error || size == 0)
                co_return;

            co_await asio::async_write(peer, asio::buffer(buffer.data(), size), asio::redirect_error(use_awaitable, error));
            if (error)
                co_return;
        }
    }

    asio::awaitable<void> accept_peers(tcp::acceptor& listener)
    {
        for (;;)
        {
            asio::error_code error;
            auto             peer = co_await listener.async_accept(asio::redirect_error(use_awaitable, error));
            if (error == asio::error::connection_aborted)
                continue;
            if (error)
                throw asio::system_error{error, "accept"};

            peer.set_option(tcp::no_delay{true}, error);
            if (!error)
                asio::co_spawn(listener.get_executor(), echo(std::move(peer)), asio::detached);
        }
    }
} // namespace

void run_asio_server(int port)
{
    asio::io_context context{1};
    tcp::acceptor    listener{context};
    listener.open(tcp::v4());
    listener.set_option(tcp::acceptor::reuse_address{true});
    listener.bind(tcp::endpoint{asio::ip::address_v4::loopback(), static_cast<unsigned short>(port)});
    listener.listen();
    std::cout << listener.local_endpoint().port() << std::endl;

    asio::co_spawn(context, accept_peers(listener), [](std::exception_ptr error) {
        if (error)
            std::rethrow_exception(error);
    });
    context.run();
}
