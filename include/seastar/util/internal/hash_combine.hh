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

#include <cstddef>
#include <cstdint>

namespace seastar::internal {

/// Mixes the hash of another value into \c seed.
///
/// Calling this for each part of a composite value, in order, gives a hash of
/// the whole. The result depends on the order.
///
/// The result isn't stable across versions, so it mustn't be stored or sent to
/// other nodes.
inline void hash_combine(size_t& seed, size_t hash) noexcept {
    // The finalizer of splitmix64, a bijection in which each input bit
    // affects all of the output bits.
    uint64_t x = seed + 0x9e3779b97f4a7c15 + hash;
    x = (x ^ (x >> 30)) * 0xbf58476d1ce4e5b9;
    x = (x ^ (x >> 27)) * 0x94d049bb133111eb;
    seed = x ^ (x >> 31);
}

}
