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
 * Copyright (C) 2025 ScyllaDB
 */

#pragma once

#include <algorithm>
#include <concepts>
#include <iterator>
#include <span>
#include <vector>
#include <seastar/core/future.hh>
#include <seastar/core/iostream.hh>

namespace seastar {
namespace util {

#if SEASTAR_API_LEVEL >= 9

template <template <typename T> class Container>
requires requires (Container<temporary_buffer<char>>& col, size_t s) {
    typename std::back_insert_iterator<Container<temporary_buffer<char>>>;
}
inline void append_buffers(Container<temporary_buffer<char>>& c, std::span<temporary_buffer<char>> bufs) {
    std::ranges::move(bufs, std::back_inserter(c));
}

/// \cond internal
namespace internal {

template <typename Container>
concept has_append_buffers = requires (Container& ct, std::span<temporary_buffer<char>> bufs) {
    { append_buffers(ct, bufs) };
};

template <typename Container>
concept has_append_buffers_gently = requires (Container& ct, std::span<temporary_buffer<char>> bufs) {
    { append_buffers_gently(ct, bufs) } -> std::same_as<future<>>;
};

}
/// \endcond

/// \brief A data sink that accumulates the buffers put into it in a container
///
/// The sink doesn't own the container. It must outlive the sink.
///
/// The buffers are handed to the container by one of two customization
/// points, which are found by argument-dependent lookup:
///
/// \code
/// void append_buffers(Container&, std::span<temporary_buffer<char>> bufs);
/// future<> append_buffers_gently(Container&, std::span<temporary_buffer<char>> bufs);
/// \endcode
///
/// Both move the buffers out of \c bufs and into the container.
///
/// \c append_buffers() does that synchronously. An overload is provided for
/// standard containers of \c temporary_buffer<char> that support
/// \c std::back_inserter.
///
/// \c append_buffers_gently() may yield while it works, for example between
/// buffers by iterating over them with \ref do_for_each(), so it suits
/// containers for which appending is expensive enough to stall the reactor.
/// The span it is given, and the buffers in it, stay valid until the future it
/// returns resolves. If it fails, the buffers it didn't consume are dropped.
/// It costs an extra allocation per put(), needed to keep the buffers alive
/// across the yields, and one more when the returned future isn't ready.
///
/// If \c append_buffers_gently() is defined for the container it is used, and
/// \c append_buffers() is used otherwise. The choice is made when the sink
/// class is instantiated, so the customization points have to be declared
/// before that.
///
/// \tparam Container the type of the container to accumulate the buffers in
/// \tparam DefaultBufferSize the default for the value returned by buffer_size()
template <typename Container, size_t DefaultBufferSize = 1024>
requires internal::has_append_buffers<Container> || internal::has_append_buffers_gently<Container>
class basic_memory_data_sink final : public data_sink_impl {
    Container& _container;
    const size_t _buffer_size;

    // Constrained so that an explicit instantiation of the class doesn't
    // instantiate it for a container that has no append_buffers_gently().
    future<> put_gently(std::span<temporary_buffer<char>> bufs)
    requires internal::has_append_buffers_gently<Container> {
        // The caller may release the storage that backs the span once put()
        // returns, so move the buffers to storage that lives until
        // append_buffers_gently() is done with them.
        std::vector<temporary_buffer<char>> stable(std::make_move_iterator(bufs.begin()), std::make_move_iterator(bufs.end()));
        std::span<temporary_buffer<char>> stable_bufs(stable);
        auto f = futurize_invoke([&] {
            return append_buffers_gently(this->_container, stable_bufs);
        });
        if (f.available()) {
            return f;
        }
        // Moving the vector doesn't move its elements, so the span stays valid.
        return f.finally([stable = std::move(stable)] {});
    }

public:
    basic_memory_data_sink(Container& ct, size_t buffer_size = DefaultBufferSize)
        : _container(ct)
        , _buffer_size(buffer_size)
    {
    }

    virtual future<> put(std::span<temporary_buffer<char>> bufs) override {
        if constexpr (internal::has_append_buffers_gently<Container>) {
            return put_gently(bufs);
        } else {
            append_buffers(this->_container, bufs);
            return make_ready_future<>();
        }
    }

    virtual future<> flush() override {
        return make_ready_future<>();
    }

    virtual future<> close() override {
        return make_ready_future<>();
    }

    virtual size_t buffer_size() const noexcept override {
        return _buffer_size;
    }
};

using memory_data_sink = basic_memory_data_sink<std::vector<temporary_buffer<char>>>;

#endif

}
}
