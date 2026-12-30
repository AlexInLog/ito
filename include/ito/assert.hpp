#pragma once

#include <ito/exceptions.hpp>

#include <cstdio>
#include <cstdlib>

// Keep this setting consistent across translation units. It affects the layout of ito::loop.
#ifndef ITO_DEBUG
    #include <source_location>

    #ifdef NDEBUG
        #define ITO_DEBUG 0
    #else
        #define ITO_DEBUG 1
    #endif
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
    #define ITO_DETAIL_ASSERT_PREFIX                                          \
        std::source_location::current().file_name() ":" ITO_DETAIL_STRINGIFY( \
            std::source_location::current().line()                            \
        ) ": ito assertion failed: "
    #define ITO_ASSERT(condition) ((condition) ? (void)0 : ::ito::details::assertion_failed(ITO_DETAIL_ASSERT_PREFIX #condition "\n"))
#else
    #define ITO_ASSERT(condition) ((void)0)
#endif
