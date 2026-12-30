#pragma once

#include <ito/exceptions.hpp>

#include <cstdio>
#include <cstdlib>

#define ITO_DEBUG 1

// Keep this setting consistent across translation units. It affects the layout of ito::loop.
#ifndef ITO_DEBUG
    #ifdef NDEBUG
        #define ITO_DEBUG 0
    #else
        #define ITO_DEBUG 1
    #endif
#endif

#if ITO_DEBUG
    #include <source_location>
#endif

namespace ito::details
{
    [[noreturn]] inline void throw_ensure(const char* reason)
    {
        throw ito::exceptions::invalid_condition{reason};
    }

    [[noreturn]] inline void assertion_failed(const char* message) noexcept
    {
        std::fputs(message, stderr);
        std::abort();
    }
} // namespace ito::details

#define ITO_ENSURE(condition)                                   \
    do                                                          \
    {                                                           \
        if (!(condition))                                       \
            ::ito::details::throw_ensure(#condition " failed"); \
    } while (false)

#if ITO_DEBUG
    #define ITO_DETAIL_STRINGIFY_IMPL(value) #value
    #define ITO_DETAIL_STRINGIFY(value)      ITO_DETAIL_STRINGIFY_IMPL(value)

    #define ITO_DETAIL_ASSERT_PREFIX __FILE__ ":" ITO_DETAIL_STRINGIFY(__LINE__) ": ito assertion failed: "

    #define ITO_ASSERT(...) ((__VA_ARGS__) ? (void)0 : ::ito::details::assertion_failed(ITO_DETAIL_ASSERT_PREFIX #__VA_ARGS__ "\n"))
#else
    #define ITO_ASSERT(...) ((void)0)
#endif
