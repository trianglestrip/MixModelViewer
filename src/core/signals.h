// Lightweight single-threaded signal/slot (event) library.
//
// Used to decouple HUD/UI-facing events (model loaded, conversion finished,
// selection changed, ...) from the systems that produce them: a producer
// calls emit(), and viewer/HUD code connects lambdas and tears them down
// through RAII Connection handles.
//
// Single-thread contract: connect(), disconnect(), clear() and emit() must
// all happen on one thread (the main/UI thread). No locking is performed on
// purpose; cross-thread use is undefined behavior.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <utility>
#include <vector>

namespace fvm {

namespace detail {

// Type-erased view of a Signal's slot list. Connection is non-template, yet
// it must be able to query and remove its slot in every Signal<Args...>
// instantiation, hence the virtual interface. It only needs the two
// operations below, never the slot signatures themselves.
class SignalState
{
public:
    virtual ~SignalState() = default;

    // Removes the slot with the given id. Returns false when the id is not
    // (or no longer) connected.
    virtual bool disconnect(uint64_t id) = 0;

    virtual bool contains(uint64_t id) const = 0;
};

} // namespace detail

// RAII connection handle returned by Signal::connect(). Disconnects the slot
// when destroyed or when disconnect() is called. Movable so callers can keep
// connections in containers; non-copyable.
class Connection
{
public:
    Connection() = default;
    ~Connection();

    Connection(Connection&& other) noexcept;
    Connection& operator=(Connection&& other) noexcept;
    Connection(const Connection&) = delete;
    Connection& operator=(const Connection&) = delete;

    // No-op when already detached or when the Signal is gone; never throws.
    void disconnect();

    // True while the slot is still attached to a live Signal's slot list.
    // O(n) in the number of connected slots, which is fine at UI scale.
    explicit operator bool() const;

private:
    template <typename... Args>
    friend class Signal;

    std::weak_ptr<detail::SignalState> _state;
    uint64_t _id = 0;
};

inline Connection::~Connection()
{
    disconnect();
}

inline Connection::Connection(Connection&& other) noexcept
    : _state(std::move(other._state))
    , _id(other._id)
{
    // Detach the source so its destruction will not disconnect our slot.
    other._id = 0;
}

inline Connection& Connection::operator=(Connection&& other) noexcept
{
    if (this != &other)
    {
        disconnect();
        _state = std::move(other._state);
        _id = other._id;
        other._id = 0;
    }
    return *this;
}

inline void Connection::disconnect()
{
    if (_id == 0)
        return;

    // Locking fails once the Signal is destroyed; dropping the connection
    // then is a deliberate no-op rather than a dangling access.
    if (auto state = _state.lock())
        state->disconnect(_id);

    _state.reset();
    _id = 0;
}

inline Connection::operator bool() const
{
    if (_id == 0)
        return false;

    auto state = _state.lock();
    return state && state->contains(_id);
}

// Minimal signal/slot. Slots are std::function; emit() invokes them in
// connection order. A slot may disconnect itself or any connection while
// running, and may even destroy the signal - emit() stays safe against both.
template <typename... Args>
class Signal
{
public:
    using Slot = std::function<void(Args...)>;

    Signal() = default;
    Signal(const Signal&) = delete;
    Signal& operator=(const Signal&) = delete;
    Signal(Signal&&) = delete;
    Signal& operator=(Signal&&) = delete;

    Connection connect(Slot slot);
    void emit(Args... args) const;
    void clear();
    size_t slotCount() const;

private:
    // Typed slot storage. Shared with Connections through weak_ptr so a
    // Connection may outlive its Signal: disconnecting afterwards becomes a
    // harmless no-op instead of a dangling access. Ids are never reused,
    // even across clear(), so a stale id can never alias a new slot.
    struct SlotList final : detail::SignalState
    {
        std::vector<std::pair<uint64_t, Slot>> entries;
        uint64_t nextId = 1;

        bool disconnect(uint64_t id) override
        {
            for (auto it = entries.begin(); it != entries.end(); ++it)
            {
                if (it->first == id)
                {
                    entries.erase(it);
                    return true;
                }
            }
            return false;
        }

        bool contains(uint64_t id) const override
        {
            for (const auto& entry : entries)
            {
                if (entry.first == id)
                    return true;
            }
            return false;
        }
    };

    std::shared_ptr<SlotList> _slots;
};

template <typename... Args>
Connection Signal<Args...>::connect(Slot slot)
{
    if (!_slots)
        _slots = std::make_shared<SlotList>();

    const uint64_t id = _slots->nextId++;
    _slots->entries.emplace_back(id, std::move(slot));

    Connection connection;
    connection._state = _slots;
    connection._id = id;
    return connection;
}

template <typename... Args>
void Signal<Args...>::emit(Args... args) const
{
    // Re-entrancy strategy: snapshot the entry vector up front and re-check
    // each entry against the live list before invoking it. Taking shared
    // ownership of the state plus the snapshot means a slot may connect,
    // disconnect or even destroy this Signal mid-emit without invalidating
    // our iteration. The one-shot snapshot copy is the only allocation in
    // the emit path and is accepted on purpose.
    const auto state = _slots;
    if (!state)
        return;

    const auto snapshot = state->entries;
    for (const auto& entry : snapshot)
    {
        // A slot that ran earlier in this emit may have disconnected this
        // entry; the liveness check guarantees removed slots are never
        // invoked. Entries connected mid-emit are not in the snapshot and
        // therefore wait until the next emit.
        if (!state->contains(entry.first))
            continue;

        // Empty functions would throw bad_function_call; slots connected
        // through connect() can legitimately be empty std::function objects.
        if (!entry.second)
            continue;

        // Args travel by value, so each slot works on its own copy and
        // cannot observe mutations made by another slot.
        entry.second(args...);
    }
}

template <typename... Args>
void Signal<Args...>::clear()
{
    if (_slots)
        _slots->entries.clear();
}

template <typename... Args>
size_t Signal<Args...>::slotCount() const
{
    return _slots ? _slots->entries.size() : 0;
}

} // namespace fvm
