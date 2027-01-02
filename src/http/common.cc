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
 * Copyright 2015 Cloudius Systems
 */


#include <memory>
#include <utility>
#include <numeric>
#include <span>
#include <stdexcept>

#include <seastar/http/common.hh>
#include <seastar/core/iostream-impl.hh>

namespace seastar {

namespace httpd {

operation_type str2type(const sstring& type) {
    if (type == "DELETE") {
        return DELETE;
    }
    if (type == "POST") {
        return POST;
    }
    if (type == "PUT") {
        return PUT;
    }
    if (type == "HEAD") {
        return HEAD;
    }
    if (type == "OPTIONS") {
        return OPTIONS;
    }
    if (type == "TRACE") {
        return TRACE;
    }
    if (type == "CONNECT") {
        return CONNECT;
    }
    if (type == "PATCH") {
        return PATCH;
    }
    return GET;
}

sstring type2str(operation_type type) {
    if (type == DELETE) {
        return "DELETE";
    }
    if (type == POST) {
        return "POST";
    }
    if (type == PUT) {
        return "PUT";
    }
    if (type == HEAD) {
        return "HEAD";
    }
    if (type == OPTIONS) {
        return "OPTIONS";
    }
    if (type == TRACE) {
        return "TRACE";
    }
    if (type == CONNECT) {
        return "CONNECT";
    }
    if (type == PATCH) {
        return "PATCH";
    }
    return "GET";
}

}

namespace http {
namespace internal {

static constexpr size_t default_body_sink_buffer_size = 32000;

// Data sinks below are running "on top" of socket output stream and provide
// reliable and handy way of generating request bodies according to selected
// encoding type and content-length.
//
// Respectively, both .close() methods should not close the underlying stream,
// because the socket in question may continue being in use for keep-alive
// connections, and closing it would just break the keep-alive-ness

body_stopped_error::body_stopped_error()
        : std::runtime_error("stopped sending the body: the server answered, the connection failed or the request was aborted before all of it was sent") {
}

std::exception_ptr make_body_stopped_error() {
    return std::make_exception_ptr(body_stopped_error());
}

// Whether a write failed because the peer reset or closed the connection, which ends reading from it too. The
// error of the socket may come nested in another, as in one of a TLS session.
static bool breaks_connection(std::exception_ptr ep) {
    while (ep) {
        try {
            std::rethrow_exception(ep);
        } catch (const std::system_error& e) {
            // As error conditions, so that a code of another category that maps to them matches too, such as
            // one of std::generic_category().
            if (e.code() == std::errc::broken_pipe || e.code() == std::errc::connection_reset) {
                return true;
            }
            auto nested = dynamic_cast<const std::nested_exception*>(&e);
            ep = nested ? nested->nested_ptr() : nullptr;
        } catch (const std::nested_exception& nested) {
            ep = nested.nested_ptr();
        } catch (...) {
            return false;
        }
    }
    return false;
}

future<> note_broken_connection(future<> written, bool* broken) {
    if (broken == nullptr) {
        return written;
    }
    return std::move(written).handle_exception([broken] (std::exception_ptr ep) {
        if (breaks_connection(ep)) {
            *broken = true;
        }
        return make_exception_future<>(std::move(ep));
    });
}

class http_chunked_data_sink_impl : public data_sink_impl {
    output_stream<char>& _out;
    const bool* _stop;
    bool* _connection_broken;

    future<> write_size(size_t s) {
        auto req = format("{:x}\r\n", s);
        return _out.write(req);
    }
public:
    http_chunked_data_sink_impl(output_stream<char>& out, const bool* stop, bool* connection_broken)
            : _out(out), _stop(stop), _connection_broken(connection_broken) {
    }
#if SEASTAR_API_LEVEL >= 9
    future<> put(std::span<temporary_buffer<char>> data) override {
        if (_stop && *_stop) {
            return make_exception_future<>(make_body_stopped_error());
        }
        size_t size = std::accumulate(data.begin(), data.end(), size_t(0),
                [] (size_t s, const auto& b) { return s + b.size(); });
        if (size == 0) {
            // size 0 chunk should be ignored, some server
            // may consider it an end of message
            return make_ready_future<>();
        }
        // The span is only valid synchronously, so move the buffers into
        // an owning vector before any suspension. The chunk size header and
        // trailing CRLF go through small buffered writes, while the user's
        // payload is forwarded as a span over the owned vector so the
        // underlying output_stream can splice it into its zero-copy queue
        // without copying user data.
        auto buffers = std::vector<temporary_buffer<char>>(
                std::make_move_iterator(data.begin()),
                std::make_move_iterator(data.end()));
        return note_broken_connection(write_size(size).then([this, buffers = std::move(buffers)] () mutable {
            if (_stop && *_stop) {
                // Stopped while the size was being written. A stopped body ends the connection, so the chunk
                // need not be completed.
                return make_exception_future<>(make_body_stopped_error());
            }
            return _out.write(std::span<temporary_buffer<char>>(buffers));
        }).then([this] {
            return _out.write("\r\n", 2);
        }), _connection_broken);
    }
#else
    virtual future<> put(net::packet data) override {
        return data_sink_impl::fallback_put(std::move(data));
    }
    using data_sink_impl::put;
    virtual future<> put(temporary_buffer<char> buf) override {
        return do_put(std::move(buf));
    }
#endif
private:
    future<> do_put(temporary_buffer<char> buf) {
        if (_stop && *_stop) {
            return make_exception_future<>(make_body_stopped_error());
        }
        if (buf.size() == 0) {
            // size 0 buffer should be ignored, some server
            // may consider it an end of message
            return make_ready_future<>();
        }
        auto size = buf.size();
        return note_broken_connection(write_size(size).then([this, buf = std::move(buf)] () mutable {
            if (_stop && *_stop) {
                // As in put() above.
                return make_exception_future<>(make_body_stopped_error());
            }
            return _out.write(buf.get(), buf.size());
        }).then([this] () mutable {
            return _out.write("\r\n", 2);
        }), _connection_broken);
    }
    virtual future<> close() override {
        return  make_ready_future<>();
    }
};

class http_chunked_data_sink : public data_sink {
public:
    http_chunked_data_sink(output_stream<char>& out, const bool* stop, bool* connection_broken)
        : data_sink(std::make_unique<http_chunked_data_sink_impl>(
                out, stop, connection_broken)) {}
};

output_stream<char> make_http_chunked_output_stream(output_stream<char>& out, const bool* stop, bool* connection_broken) {
    output_stream_options opts;
    opts.trim_to_size = true;
    return output_stream<char>(http_chunked_data_sink(out, stop, connection_broken), default_body_sink_buffer_size, opts);
}

class http_content_length_data_sink_impl : public data_sink_impl {
    output_stream<char>& _out;
    const size_t _limit;
    size_t& _bytes_written;
    const bool* _stop;
    bool* _connection_broken;

public:
    http_content_length_data_sink_impl(output_stream<char>& out, size_t total_len, size_t& bytes_written, const bool* stop, bool* connection_broken)
            : _out(out)
            , _limit(total_len)
            , _bytes_written(bytes_written)
            , _stop(stop)
            , _connection_broken(connection_broken)
    {
        // at the very beginning, 0 bytes were written
        _bytes_written = 0;
    }
#if SEASTAR_API_LEVEL >= 9
    future<> put(std::span<temporary_buffer<char>> data) override {
        if (_stop && *_stop) {
            return make_exception_future<>(make_body_stopped_error());
        }
        size_t size = std::accumulate(data.begin(), data.end(), size_t(0), [] (size_t s, const auto& b) { return s + b.size(); });
        if (size == 0) {
            return make_ready_future<>();
        }
        if (_bytes_written + size > _limit) {
            return make_exception_future<>(std::runtime_error(format("body content length overflow: want {} limit {}", _bytes_written + size, _limit)));
        }
        return note_broken_connection(_out.write(data), _connection_broken).then([this, size] {
            _bytes_written += size;
        });
    }
#else
    virtual future<> put(net::packet data) override {
        if (_stop && *_stop) {
            return make_exception_future<>(make_body_stopped_error());
        }
        auto size = data.len();
        if (size == 0) {
            return make_ready_future<>();
        }
        if (_bytes_written + size > _limit) {
            return make_exception_future<>(std::runtime_error(format("body content length overflow: want {} limit {}", _bytes_written + size, _limit)));
        }
        return note_broken_connection(_out.write(std::move(data)), _connection_broken).then([this, size] {
            _bytes_written += size;
        });
    }
    using data_sink_impl::put;
    virtual future<> put(temporary_buffer<char> buf) override {
        if (_stop && *_stop) {
            return make_exception_future<>(make_body_stopped_error());
        }
        auto size = buf.size();
        if (size == 0) {
            return make_ready_future<>();
        }

        if (_bytes_written + size > _limit) {
            return make_exception_future<>(std::runtime_error(format("body content length overflow: want {} limit {}", _bytes_written + buf.size(), _limit)));
        }

        return note_broken_connection(_out.write(buf.get(), size), _connection_broken).then([this, size] {
            _bytes_written += size;
        });
    }
#endif
    virtual future<> close() override {
        return make_ready_future<>();
    }
};

class http_content_length_data_sink : public data_sink {
public:
    http_content_length_data_sink(output_stream<char>& out, size_t total_len, size_t& bytes_written, const bool* stop, bool* connection_broken)
        : data_sink(std::make_unique<http_content_length_data_sink_impl>(out, total_len, bytes_written, stop, connection_broken))
    {
    }
};

output_stream<char> make_http_content_length_output_stream(output_stream<char>& out, size_t total_len, size_t& bytes_written, const bool* stop, bool* connection_broken) {
    output_stream_options opts;
    opts.trim_to_size = true;
    return output_stream<char>(http_content_length_data_sink(out, total_len, bytes_written, stop, connection_broken), default_body_sink_buffer_size, opts);
}

}
}

}

