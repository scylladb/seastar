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
 * Copyright (C) 2026-present ScyllaDB
 */

#pragma once

#include <algorithm>
#include <concepts>
#include <cstddef>
#include <exception>
#include <functional>
#include <ranges>
#include <type_traits>
#include <utility>

#include <seastar/core/coroutine.hh>
#include <seastar/core/preempt.hh>
#include <seastar/core/task.hh>
#include <seastar/core/internal/current_task.hh>
#include <seastar/util/assert.hh>

namespace seastar::coroutine {

/// \cond internal
namespace internal {

inline constexpr size_t default_preemptible_batch_size = 128;

// Calls a synchronous step function until it returns true, checking for
// preemption between calls. The fast path, where no preemption is needed,
// runs entirely within await_ready(), without suspending or allocating.
// When preempted, the awaiter schedules itself, and resumes the awaiting
// coroutine only when done.
template <std::invocable Step>
requires std::same_as<std::invoke_result_t<Step&>, bool>
class [[nodiscard("must co_await the returned object")]] preemptible_loop final : task {
    Step _step;
    std::exception_ptr _ex;
    std::coroutine_handle<> _when_done;
    task* _waiting_task = nullptr;

    // Returns true when done, false if preempted.
    bool run() noexcept {
        try {
            while (!_step()) {
                if (need_preempt()) {
                    return false;
                }
            }
        } catch (...) {
            _ex = std::current_exception();
        }
        return true;
    }

public:
    explicit preemptible_loop(Step step) : _step(std::move(step)) {}

    preemptible_loop(const preemptible_loop&) = delete;
    preemptible_loop& operator=(const preemptible_loop&) = delete;

    bool await_ready() noexcept {
        return run();
    }

    template <typename T>
    void await_suspend(std::coroutine_handle<T> h SEASTAR_COROUTINE_LOC_PARAM) noexcept {
        SEASTAR_COROUTINE_LOC_STORE(h.promise());
        _when_done = h;
        _waiting_task = &h.promise();
        schedule(this);
    }

    void await_resume() {
        if (_ex) [[unlikely]] {
            std::rethrow_exception(std::move(_ex));
        }
    }

    virtual void run_and_dispose() noexcept override {
        if (run()) {
            seastar::internal::set_current_task(_waiting_task);
            // This destroys the awaiter, so don't touch it afterwards.
            _when_done.resume();
        } else {
            schedule(this);
        }
    }

    virtual task* waiting_task() noexcept override {
        return _waiting_task;
    }
};

}
/// \endcond

/// Invoke a synchronous function on each element of a range, yielding if needed.
///
/// `preemptible_for_each()` is a preemptible replacement for a loop that calls
/// \ref maybe_yield for each element. The elements are processed in batches,
/// and preemption is checked for only between batches. This amortizes the cost
/// of the check, and since the loop over a batch cannot yield, the compiler is
/// free to optimize it.
///
/// Example
///
/// ```
/// future<> merge(std::map<int, int>& to, const std::map<int, int>& from) {
///     co_await coroutine::preemptible_for_each(from, [&] (const auto& entry) {
///         to[entry.first] += entry.second;
///     });
/// }
/// ```
///
/// The function must be synchronous. If processing an element involves waiting
/// for a future, use a regular loop and `co_await` the future in its body.
/// `co_await` already checks for preemption, even if the future is available.
///
/// If the function throws, iteration stops and the exception is re-thrown
/// from the `co_await` expression.
///
/// The returned object must be awaited immediately, in the expression that
/// creates it. Until it resolves, the range must be kept alive, and must not be
/// modified in a way that invalidates its iterators, including by other fibers
/// that run when it yields.
///
/// \param range the range to iterate over. It is not copied.
/// \param func a function accepting a reference to an element, and returning
///        `void`. In particular, it cannot be a coroutine.
/// \param batch_size number of elements to process between preemption checks.
///        Must be greater than zero. Processing a batch should take much less
///        than the task quota, so reduce it if \c func is expensive.
/// \return an awaitable that resolves when all elements were processed.
template <std::ranges::input_range Range, typename Func>
requires std::invocable<Func&, std::ranges::range_reference_t<Range>>
    && std::is_void_v<std::invoke_result_t<Func&, std::ranges::range_reference_t<Range>>>
[[nodiscard("must co_await the returned object")]]
auto preemptible_for_each(Range&& range, Func func, size_t batch_size = internal::default_preemptible_batch_size) {
    SEASTAR_ASSERT(batch_size > 0);
    return internal::preemptible_loop([it = std::ranges::begin(range), end = std::ranges::end(range),
            func = std::move(func), batch_size] () mutable -> bool {
        // Iterate using a local variable, so the compiler doesn't have to
        // assume that func modifies the iterator.
        auto i = std::move(it);
        if constexpr (std::ranges::random_access_range<Range>
                && std::sized_sentinel_for<std::ranges::sentinel_t<Range>, std::ranges::iterator_t<Range>>) {
            // Finding the end of the batch is cheap, and leaves the loop with a
            // single exit condition, which compilers optimize better.
            const auto n = std::min(static_cast<size_t>(end - i), batch_size);
            const auto batch_end = i + static_cast<std::ranges::range_difference_t<Range>>(n);
            for (; i != batch_end; ++i) {
                std::invoke(func, *i);
            }
        } else {
            for (auto n = batch_size; n && i != end; --n, ++i) {
                std::invoke(func, *i);
            }
        }
        it = std::move(i);
        return it == end;
    });
}

}
