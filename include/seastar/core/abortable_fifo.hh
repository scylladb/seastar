/*
 * This file is open source software, licensed to you under the terms
 * of the Apache License, Version 2.0 (the "License").  See the NOTICE file
 * distributed with this work for additional information regarding copyright
 * ownership.  You may not use this file except in compliance with the License.
 *
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing,
 * software distributed under the License is distributed on an
 * "AS IS" BASIS, WITHOUT WARRANTIES OR CONDITIONS OF ANY
 * KIND, either express or implied.  See the License for the
 * specific language governing permissions and limitations
 * under the License.
 */
/*
 * Copyright (C) 2022 ScyllaDB
 */

#pragma once

#include <seastar/core/abort_source.hh>
#include <seastar/core/future.hh>
#include <seastar/util/assert.hh>

#include <algorithm>
#include <array>
#include <iterator>
#include <list>
#include <memory>
#include <boost/intrusive/list.hpp>
#include <optional>
#include <type_traits>
#include <utility>

namespace seastar {

namespace internal {

// Test if aborter has call operator accepting optional exception_ptr
template <typename Aborter, typename T>
concept aborter_ex = std::is_nothrow_invocable_r_v<void, Aborter, T&, const std::optional<std::exception_ptr>&>;

template <typename Aborter, typename T>
concept aborter = std::is_nothrow_invocable_r_v<void, Aborter, T&> || aborter_ex<Aborter, T>;

// An aborter that also wants to know when an aborted element has left the
// container, for example to serve the elements behind it.
template <typename Aborter>
concept aborter_with_after_abort = requires (Aborter& a) {
    { a.after_abort() } noexcept;
};

// This class satisfies 'aborter' concept and is used by default
template<typename... T>
struct noop_aborter {
    void operator()(T...) noexcept {};
};


/// Container for elements with support for cancellation of entries.
///
/// OnAbort is a functor which will be called with a reference to T right before it expires.
/// T is removed and destroyed from the container immediately after OnAbort returns.
/// OnAbort callback must not modify the container, it can only modify its argument.
/// If OnAbort also has a noexcept member function after_abort(), it is called
/// after the expired element has left the container (it is no longer counted,
/// or reachable through front()), and may modify the container.
///
/// The container can only be moved before any elements are pushed.
///
template <typename T, typename OnAbort = noop_aborter<T>>
requires aborter<OnAbort, T>
class abortable_fifo {
private:
    // Keep the singleton representation small. Only entries in pooled chunks
    // need a non-owning pointer to their chunk.
    struct entry_base {
        std::optional<T> payload;
        optimized_optional<abort_source::subscription> sub;
        entry_base(T&& value) : payload(std::move(value)) {}
        entry_base(const T& value) : payload(value) {}
        entry_base(T value, abortable_fifo& fifo, abort_source& as) {
            reset(std::move(value), fifo, as);
        }
        void reset() noexcept {}
        void reset(T&& value) { payload.emplace(std::move(value)); }
        void reset(const T& value) { payload.emplace(value); }
        void reset(T&& value, abortable_fifo& fifo, abort_source& as) {
            payload.emplace(std::move(value));
            try {
                sub = as.subscribe([this, &fifo] (const std::optional<std::exception_ptr>& ex) noexcept {
                    fifo.expire(*this, ex);
                });
            } catch (...) {
                payload.reset();
                throw;
            }
        }
        entry_base() = default;
        entry_base(entry_base&&) = delete;
        entry_base(const entry_base&) = delete;
    };

    struct chunk;
    struct entry : entry_base {
        chunk* owner = nullptr;
        // The members initialize their empty state without clearing unused storage.
        entry() noexcept {}
    };
    static_assert(std::is_nothrow_default_constructible_v<entry>);
    using chunks = std::list<chunk>;
    static constexpr size_t chunk_size = 128;
    struct chunk {
        union slot {
            entry value;
            slot() noexcept {}
            ~slot() {}
        };
        std::array<slot, chunk_size> nodes;
        boost::intrusive::list_member_hook<> link;
        typename chunks::iterator position;
        size_t read = 0;
        size_t write = 0;
        size_t live = 0;

        // Value-initialization must not clear the unconstructed entry slots.
        chunk() noexcept {}

        void clear() noexcept {
            for (size_t i = 0; i != write; ++i) {
                std::destroy_at(&nodes[i].value);
            }
            read = write = live = 0;
        }

        ~chunk() { clear(); }
    };
    using chunk_list = boost::intrusive::list<chunk,
            boost::intrusive::member_hook<chunk, decltype(chunk::link), &chunk::link>>;

    struct storage {
        // Owning chunks never move. The intrusive lists only track which
        // chunks contain live entries and which are available for reuse.
        chunk initial;
        chunks additional;
        chunk_list active;
        chunk_list spare;
        size_t capacity = chunk_size;
        size_t reserved = 0;

        storage() { spare.push_back(initial); }

        void add_chunk() {
            additional.emplace_back();
            auto position = std::prev(additional.end());
            position->position = position;
            spare.push_back(*position);
            capacity += chunk_size;
        }

        entry& acquire() {
            if (active.empty() || active.back().write == chunk_size) {
                if (spare.empty()) {
                    add_chunk();
                }
                auto& c = spare.front();
                spare.pop_front();
                active.push_back(c);
            }
            auto& c = active.back();
            auto& e = *std::construct_at(&c.nodes[c.write].value);
            e.owner = &c;
            ++c.write;
            ++c.live;
            return e;
        }

        void trim_spares() noexcept {
            // Keep one spare chunk, or explicit reserved capacity. The
            // embedded initial chunk cannot be freed separately from storage.
            while (spare.size() > 1 && capacity - chunk_size >= reserved) {
                auto position = spare.begin();
                if (&*position == &initial) {
                    ++position;
                }
                auto& c = *position;
                spare.erase(position);
                capacity -= chunk_size;
                additional.erase(c.position);
            }
        }

        void release(entry& e) noexcept {
            auto& c = *e.owner;
            // Expiry resets the payload before releasing its unlinked callback.
            // An intact payload without a live subscription needs no detachment.
            if (!e.payload || e.sub) {
                e.sub = std::nullopt;
            }
            e.payload.reset();
            if (--c.live) {
                // Tombstones remain only in chunks pinned by live entries.
                // Advancing across them visits at most chunk_size slots.
                while (!c.nodes[c.read].value.payload) {
                    ++c.read;
                }
                return;
            }
            active.erase(active.iterator_to(c));
            c.clear();
            spare.push_back(c);
            trim_spares();
        }

        entry& front() noexcept {
            auto& c = active.front();
            return c.nodes[c.read].value;
        }

        entry& back() noexcept {
            auto& c = active.back();
            auto i = c.write;
            while (!c.nodes[--i].value.payload) {
            }
            return c.nodes[i].value;
        }
    };

    std::unique_ptr<entry_base> _front;
    // Without reserve() or earlier multiple entries, an empty or singleton
    // queue needs no pool or its bookkeeping.
    std::unique_ptr<storage> _storage;
    OnAbort _on_abort;
    size_t _size = 0;

    template <typename... Args>
    entry& append(Args&&... args) {
        if (!_storage) {
            _storage = std::make_unique<storage>();
        }
        auto& e = _storage->acquire();
        try {
            e.reset(std::forward<Args>(args)...);
        } catch (...) {
            _storage->release(e);
            trim_storage();
            throw;
        }
        return e;
    }

    void trim_storage() noexcept {
        if (!_size && _storage && !_storage->reserved) {
            _storage.reset();
        }
    }

    void retire(entry& e) noexcept {
        _storage->release(e);
    }

    // Expiry can destroy the entry and its currently executing subscription.
    // Only the container may be used after retiring the entry.
    void expire(entry_base& e, const std::optional<std::exception_ptr>& ex_opt) noexcept {
        if constexpr (aborter_ex<OnAbort, T>) {
            _on_abort(*e.payload, ex_opt);
        } else {
            _on_abort(*e.payload);
        }
        e.payload.reset();
        --_size;
        if (_front.get() == &e) {
            _front.reset();
        } else {
            retire(static_cast<entry&>(e));
        }
        trim_storage();
        if constexpr (aborter_with_after_abort<OnAbort>) {
            _on_abort.after_abort();
        }
    }
public:
    abortable_fifo() noexcept = default;
    abortable_fifo(OnAbort on_abort) noexcept(std::is_nothrow_move_constructible_v<OnAbort>) : _on_abort(std::move(on_abort)) {}

    abortable_fifo(abortable_fifo&& o) noexcept
            : abortable_fifo(std::move(o._on_abort)) {
        // entry objects hold a reference to this so non-empty containers cannot be moved.
        SEASTAR_ASSERT(o._size == 0);
    }

    abortable_fifo& operator=(abortable_fifo&& o) noexcept {
        if (this != &o) {
            this->~abortable_fifo();
            new (this) abortable_fifo(std::move(o));
        }
        return *this;
    }

    /// Checks if container contains any elements
    ///
    /// \note Inside OnAbort callback, the expired element is still contained.
    ///
    /// \return true if and only if there are any elements contained.
    bool empty() const noexcept {
        return _size == 0;
    }

    /// Equivalent to !empty()
    explicit operator bool() const noexcept {
        return !empty();
    }

    /// Returns a reference to the element in the front.
    /// Valid only when !empty().
    T& front() noexcept {
        if (_front) {
            return *_front->payload;
        }
        return *_storage->front().payload;
    }

    /// Returns a reference to the element in the front.
    /// Valid only when !empty().
    const T& front() const noexcept {
        if (_front) {
            return *_front->payload;
        }
        return *_storage->front().payload;
    }

    /// Returns the number of elements contained.
    ///
    /// \note Expired elements are not contained. Expiring element is still contained when OnAbort is called.
    size_t size() const noexcept {
        return _size;
    }

    /// Reserves storage in the container for at least 'size' elements.
    ///
    /// Doesn't give any guarantees about exception safety of subsequent push_back().
    void reserve(size_t size) {
        if (!size) {
            return;
        }
        if (!_storage) {
            _storage = std::make_unique<storage>();
        }
        _storage->reserved = std::max(_storage->reserved, size);
        while (_storage->capacity < size) {
            _storage->add_chunk();
        }
    }

    /// Adds element to the back of the queue.
    /// The element will never expire.
    void push_back(const T& payload) {
        if (_size == 0) {
            _front = std::make_unique<entry_base>(payload);
        } else {
            append(payload);
        }
        ++_size;
    }

    /// Adds element to the back of the queue.
    /// The element will never expire.
    void push_back(T&& payload) {
        if (_size == 0) {
            _front = std::make_unique<entry_base>(std::move(payload));
        } else {
            append(std::move(payload));
        }
        ++_size;
    }

    /// Adds element to the back of the queue.
    /// The element will expire when abort source is triggered.
    void push_back(T&& payload, abort_source& as) {
        if (as.abort_requested()) {
            if constexpr (aborter_ex<OnAbort, T>) {
                _on_abort(payload, std::nullopt);
            } else {
                _on_abort(payload);
            }
            return;
        }
        if (_size == 0) {
            _front = std::make_unique<entry_base>(std::move(payload), *this, as);
        } else {
            append(std::move(payload), *this, as);
        }
        ++_size;
    }

    /// Create element in place at the back of the queue.
    template<typename... U>
    T& emplace_back(U&&... args) {
        if (_size == 0) {
            _front = std::make_unique<entry_base>();
            _front->payload.emplace(std::forward<U>(args)...);
            _size = 1;
            return *_front->payload;
        } else {
            auto& e = append();
            try {
                e.payload.emplace(std::forward<U>(args)...);
            } catch (...) {
                retire(e);
                trim_storage();
                throw;
            }
            ++_size;
            return *e.payload;
        }
    }

    /// Make an element at the back of the queue abortable
    /// The element will expire when abort source is triggered.
    /// Valid only when !empty().
    /// Cannot be called on an element that si already associated
    /// with an abort source.
    void make_back_abortable(abort_source& as) {
        entry_base* e = _front.get();
        if (_storage && !_storage->active.empty()) {
            e = &_storage->back();
        }
        SEASTAR_ASSERT(!e->sub);
        auto aborter = [this, e] (const std::optional<std::exception_ptr>& ex_opt) noexcept {
            expire(*e, ex_opt);
        };
        if (as.abort_requested()) {
            aborter(as.abort_requested_exception_ptr());
            return;
        }
        e->sub = as.subscribe(std::move(aborter));
    }

    /// Removes the element at the front.
    /// Can be called only if !empty().
    void pop_front() noexcept {
        --_size;
        if (_front) {
            _front.reset();
        } else {
            retire(_storage->front());
        }
        trim_storage();
    }
};

}
}

