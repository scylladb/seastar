/*
 * This file is open source software, licensed to you under the terms
 * of the Apache License, Version 2.0. See the NOTICE file distributed
 * with this work for additional information regarding copyright
 * ownership.
 *
 * You may obtain a copy of the License at
 *
 *   http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */
#pragma once

#include <cstddef>
#include <stdexcept>

#include <seastar/net/packet.hh>

namespace seastar {
namespace virtio {

inline std::size_t validate_ring_size(std::size_t ring_size) {
    if (ring_size < 2) {
        throw std::invalid_argument("Virtio ring size must be at least 2");
    }
    return ring_size;
}

// TX admission reserves one additional descriptor for the Virtio header.
// Linearize packets whose fragment count would exceed an empty ring.
inline bool linearize_if_oversized(net::packet& p, std::size_t ring_size) {
    const auto required = static_cast<std::size_t>(p.nr_frags()) + 1;
    if (required <= ring_size) {
        return false;
    }
    p.linearize();
    return true;
}

struct tx_packet_admission {
    bool linearized;
    bool ready;
};

// Apply TX admission in order: make packets that cannot fit an empty ring
// postable, then check whether enough descriptors are currently available.
inline tx_packet_admission prepare_tx_packet(net::packet& p, std::size_t ring_size,
        std::size_t available_descriptors) {
    const bool linearized = linearize_if_oversized(p, ring_size);
    const auto required = static_cast<std::size_t>(p.nr_frags()) + 1;
    return {linearized, required <= available_descriptors};
}

}
}
