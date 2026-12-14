#include <catch2/catch_template_test_macros.hpp>
#include <catch2/catch_test_macros.hpp>
#include <ito/loop.hpp>

#include <array>
#include <memory>
#include <utility>

namespace
{
    struct small_callback
    {
        std::shared_ptr<int> token;

        void operator()() const noexcept { ++*token; }
    };

    struct big_callback
    {
        std::shared_ptr<int> token;
        std::array<int, 16>  padding{};

        void operator()() const noexcept { *token += 1 + padding.front(); }
    };
} // namespace

TEMPLATE_TEST_CASE("scheduled_callback owns its callable across moves", "", small_callback, big_callback)
{
    ito::loop loop{};
    auto      token = std::make_shared<int>(0);

    auto verify_move = [&](auto source) {
        REQUIRE(token.use_count() == 2);

        const auto target = std::move(source);
        // the callable moved rather than being copied: exactly one owner besides `token`
        REQUIRE(token.use_count() == 2);

        loop.run_until_complete([]() -> ito::coro<> {
            co_return;
        }());
        REQUIRE(*token == 1);
        REQUIRE(token.use_count() == 1);
    };

    SECTION("typed handle")
    {
        verify_move(loop.schedule(TestType{.token = token}));
    }
    SECTION("type-erased handle")
    {
        verify_move(loop.schedule(TestType{.token = token}, ito::type_erased));
    }

    // destroying both the moved-from source and the target destroys the callable exactly once
    REQUIRE(token.use_count() == 1);
}
