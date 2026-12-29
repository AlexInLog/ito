#pragma once

#include <ito/exceptions.hpp>

#include <cstdio>
#include <cstdlib>

// Keep this setting consistent across translation units. It affects the layout of ito::loop.
#ifndef ITO_DEBUG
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

    [[noreturn]] inline void assertion_failed(const char* condition, const char* file, int line) noexcept
    {
        std::fprintf(stderr, "%s:%d: ito assertion failed: %s\n", file, line, condition);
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
    #define ITO_ASSERT(condition) ((condition) ? (void)0 : ::ito::details::assertion_failed(#condition, __FILE__, __LINE__))
#else
    #define ITO_ASSERT(condition) ((void)0)
#endif
