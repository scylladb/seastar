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
 * Copyright (C) 2026 ScyllaDB
 */

#pragma once

#ifdef SEASTAR_IMPORT_STD
import std;
#else
#include <atomic>
#endif

namespace seastar {

/// \cond internal
namespace internal {

// Set while the stall detector must not take a backtrace on this OS thread,
// see begin_stall_detector_suppress_backtrace().
extern constinit thread_local std::atomic_flag g_stall_detector_suppress_backtrace;

// Whether the stall detector must not take a backtrace on this OS thread now.
// Safe to call from a signal handler.
inline bool stall_detector_backtrace_suppressed() noexcept {
    std::atomic_signal_fence(std::memory_order_seq_cst);
    return g_stall_detector_suppress_backtrace.test(std::memory_order_relaxed);
}

}
/// \endcond

/// Tells the stall detector not to take a backtrace, until
/// end_stall_detector_suppress_backtrace() is called.
///
/// The stall detector reports a stall with a backtrace, which it takes in a
/// signal handler. In some code, taking a backtrace isn't safe: for example,
/// a stack switch, such as glibc's swapcontext(), loads the new stack pointer
/// before it finishes, and until then the unwind information describes the
/// old stack, so the unwinder may follow a bogus return address and crash.
/// Such code should be between begin_stall_detector_suppress_backtrace()
/// and end_stall_detector_suppress_backtrace(). A stall there is still
/// detected and reported, but without a backtrace.
///
/// Seastar calls these functions during seastar::thread switches, and an
/// application that switches stacks by itself should also call
/// begin_stall_detector_suppress_backtrace() right before switching stacks,
/// and end_stall_detector_suppress_backtrace() as the first thing after
/// arriving on the other stack.
///
/// The calls don't nest: the first call to
/// end_stall_detector_suppress_backtrace() lets the stall detector take
/// backtraces again. Both calls must be made on the same OS thread, but they
/// don't have to be in the same function, or on the same stack.
inline void begin_stall_detector_suppress_backtrace() noexcept {
    internal::g_stall_detector_suppress_backtrace.test_and_set(std::memory_order_relaxed);
    std::atomic_signal_fence(std::memory_order_seq_cst);
}

/// Lets the stall detector take backtraces again.
///
/// See begin_stall_detector_suppress_backtrace().
inline void end_stall_detector_suppress_backtrace() noexcept {
    std::atomic_signal_fence(std::memory_order_seq_cst);
    internal::g_stall_detector_suppress_backtrace.clear(std::memory_order_relaxed);
}

}
