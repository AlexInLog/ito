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
        ~intrusive_ready_node() noexcept = default;

        intrusive_ready_node(const intrusive_ready_node&)            = delete;
        intrusive_ready_node& operator=(const intrusive_ready_node&) = delete;
        intrusive_ready_node& operator=(intrusive_ready_node&&)      = delete;

        // could_block_till - specifies how long this run could work in sync mode:
        // nullopt -> not allowed to block
        // zero - unfinite wait allowed (no any other work to do)
        // timepoint -> till this timepoint (some other timers scheduled till this time)
        void run(std::optional<std::chrono::steady_clock::time_point> could_block_till) noexcept { m_ops->invoke(*this, could_block_till); }

        // Called after the loop removes an entry during teardown. Only loop-owned entries destroy themselves here.
        void discard() noexcept
        {
            if (m_ops->discard)
                m_ops->discard(*this);
        }

    protected:
        struct ops
        {
            using invoke_fn =
                void (*)(intrusive_ready_node& self, std::optional<std::chrono::steady_clock::time_point> could_block_till) noexcept;
            invoke_fn invoke{};
            void (*discard)(intrusive_ready_node& self) noexcept {};
        };

        explicit intrusive_ready_node(const ops& ops) noexcept
            : m_ops(&ops)
        {
        }

        intrusive_ready_node(intrusive_ready_node&&) noexcept = default;

        // A scheduled callback clears this pointer when it consumes its payload, even through a const handle.
        mutable const ops* m_ops{}; // NOLINT(cppcoreguidelines-non-private-member-variables-in-classes)
    };
} // namespace ito::details
