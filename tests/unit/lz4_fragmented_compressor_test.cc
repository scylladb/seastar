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

#include <stdexcept>
#include <vector>

#include <lz4.h>

#include <seastar/core/byteorder.hh>
#include <seastar/core/memory.hh>
#include <seastar/rpc/lz4_fragmented_compressor.hh>
#include <seastar/rpc/rpc_types.hh>
#include <seastar/testing/thread_test_case.hh>

using namespace seastar;

namespace {

constexpr uint32_t last_chunk_flag = uint32_t(1) << 31;
// the size of a full chunk of the compressor, which no last chunk exceeds
constexpr size_t chunk_size = 32 * 1024;

// A frame that is one chunk, flagged as the last one: `n` zero bytes in one LZ4 block.
std::vector<char> last_chunk_frame(size_t n) {
    std::vector<char> in(n, 0);
    std::vector<char> frame(4 + LZ4_compressBound(n));
    int compressed = LZ4_compress_default(in.data(), frame.data() + 4, n, LZ4_compressBound(n));
    BOOST_REQUIRE_GT(compressed, 0);
    write_le<uint32_t>(frame.data(), last_chunk_flag | uint32_t(n));
    frame.resize(4 + compressed);
    return frame;
}

// A frame that is a chunk header claiming `claimed` compressed bytes, not flagged as the last
// one, followed by `present` bytes.
std::vector<char> truncated_frame(uint32_t claimed, size_t present) {
    std::vector<char> frame(4 + present, 0);
    write_le<uint32_t>(frame.data(), claimed);
    return frame;
}

// The frame in a single buffer, which takes the fast path for a single chunk.
rpc::rcv_buf one_buffer(const std::vector<char>& frame) {
    return rpc::rcv_buf(temporary_buffer<char>(frame.data(), frame.size()));
}

// The same bytes split after the header, which takes the path for several buffers.
rpc::rcv_buf two_buffers(const std::vector<char>& frame) {
    std::vector<temporary_buffer<char>> bufs;
    bufs.emplace_back(frame.data(), 4);
    bufs.emplace_back(frame.data() + 4, frame.size() - 4);
    return rpc::rcv_buf(std::move(bufs), frame.size());
}

void require_rejected(const std::vector<char>& frame) {
    rpc::lz4_fragmented_compressor c;
    BOOST_REQUIRE_THROW(c.decompress(one_buffer(frame)), std::runtime_error);
    BOOST_REQUIRE_THROW(c.decompress(two_buffers(frame)), std::runtime_error);
}

}

SEASTAR_THREAD_TEST_CASE(test_lz4_fragmented_last_chunk_of_chunk_size) {
    auto frame = last_chunk_frame(chunk_size);
    rpc::lz4_fragmented_compressor c;
    BOOST_REQUIRE_EQUAL(c.decompress(one_buffer(frame)).size, chunk_size);
    BOOST_REQUIRE_EQUAL(c.decompress(two_buffers(frame)).size, chunk_size);
}

// compress() never makes a last chunk larger than a chunk, whatever size the header claims.
SEASTAR_THREAD_TEST_CASE(test_lz4_fragmented_last_chunk_too_large) {
    require_rejected(last_chunk_frame(chunk_size + 1));
    require_rejected(last_chunk_frame(100000));
}

// The size in the header must be the decompressed size, or part of the output is never written.
SEASTAR_THREAD_TEST_CASE(test_lz4_fragmented_decompressed_size_mismatch) {
    // last chunk that decompresses to less than its header says
    auto last = last_chunk_frame(10);
    write_le<uint32_t>(last.data(), last_chunk_flag | 100);
    require_rejected(last);

    // intermediate chunk of 10 bytes, where a full chunk is expected
    auto frame = last_chunk_frame(10);
    write_le<uint32_t>(frame.data(), uint32_t(frame.size() - 4));
    auto tail = last_chunk_frame(10);
    frame.insert(frame.end(), tail.begin(), tail.end());
    require_rejected(frame);
}

// The receive buffer is kept between frames, so a claimed length must not size it.
// Keep this before any other test that claims a long chunk.
SEASTAR_THREAD_TEST_CASE(test_lz4_fragmented_claimed_length_is_not_allocated) {
    [[maybe_unused]] auto before = memory::stats().allocated_memory();
    require_rejected(truncated_frame(64 * 1024 * 1024, 8));
#ifndef SEASTAR_DEFAULT_ALLOCATOR // memory::stats() is a fixed stub with the default allocator
    BOOST_REQUIRE_LT(memory::stats().allocated_memory(), before + 16 * 1024 * 1024);
#endif
}

// A chunk that is longer than the rest of the frame, or a header that is not there.
SEASTAR_THREAD_TEST_CASE(test_lz4_fragmented_chunk_longer_than_frame) {
    require_rejected(truncated_frame(1000, 8));
    require_rejected(truncated_frame(0x7fffffff, 8));
    require_rejected(truncated_frame(8, 8));
    require_rejected(truncated_frame(0, 0));
}
