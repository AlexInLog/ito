#pragma once

#include <ito/details/utils/intrusive_queue.hpp>

#include <chrono>
#include <optional>

namespace ito::details
{
    // An entry in the loop's ready queue: a coroutine frame (its promise) or a scheduled callback. Whoever owns the
    // node owns its lifetime; destroying it unlinks it, so the loop never sees a dead entry. The loop unlinks a node
    // before calling run(), so run() may queue it again.
    class intrusive_ready_node : public utils::intrusive_queue_node
    {
    public:
        intrusive_ready_node(const intrusive_ready_node&)            = delete;
        intrusive_ready_node& operator=(const intrusive_ready_node&) = delete;
        intrusive_ready_node& operator=(intrusive_ready_node&&)      = delete;

        // could_block_till - specifies how long this run could work in sync mode:
        // nullopt -> not allowed to block
        // zero - unfinite wait allowed (no any other work to do)
        // timepoint -> till this timepoint (some other timers scheduled till this time)
        virtual void run(std::optional<std::chrono::steady_clock::time_point> could_block_till) noexcept = 0;

    protected:
        intrusive_ready_node() noexcept                       = default;
        intrusive_ready_node(intrusive_ready_node&&) noexcept = default;

        // never destroyed through this base, so the destructor needn't be virtual
        ~intrusive_ready_node() noexcept = default;
    };
} // namespace ito::details
