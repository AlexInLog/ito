#pragma once

#include <ito/details/utils/intrusive_queue.hpp>

#include <chrono>
#include <optional>
#include <utility>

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

    class auto_discard_ready_node_ptr
    {
    public:
        explicit auto_discard_ready_node_ptr(intrusive_ready_node* ptr = nullptr)
            : m_ptr{ptr}
        {
        }

        auto_discard_ready_node_ptr(const auto_discard_ready_node_ptr&)            = delete;
        auto_discard_ready_node_ptr& operator=(const auto_discard_ready_node_ptr&) = delete;

        auto_discard_ready_node_ptr(auto_discard_ready_node_ptr&& o) noexcept
            : m_ptr(std::exchange(o.m_ptr, nullptr))
        {
        }

        auto_discard_ready_node_ptr& operator=(auto_discard_ready_node_ptr&& o) noexcept
        {
            if (this != &o)
                std::swap(m_ptr, o.m_ptr);
            return *this;
        }

        ~auto_discard_ready_node_ptr() noexcept
        {
            if (m_ptr)
                m_ptr->discard();
        }

        void set(intrusive_ready_node* ptr)
        {
            if (auto old = std::exchange(m_ptr, ptr))
                old->discard();
        }
        intrusive_ready_node* extract() { return std::exchange(m_ptr, nullptr); }

        explicit operator bool() const { return !!m_ptr; }

    private:
        intrusive_ready_node* m_ptr{};
    };
} // namespace ito::details
