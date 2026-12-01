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
 * Copyright (C) 2022 Scylladb, Ltd.
 */


#include <algorithm>
#include <cassert>
#include <concepts>
#include <memory>
#include <optional>
#include <stdexcept>
#include <utility>

#include <seastar/core/coroutine.hh>
#include <seastar/core/loop.hh>
#include <seastar/core/when_all.hh>
#include <seastar/http/client.hh>
#include <seastar/http/common.hh>
#include <seastar/http/request.hh>
#include <seastar/http/reply.hh>
#include <seastar/http/response_parser.hh>
#include <seastar/http/internal/content_source.hh>
#include <seastar/util/defer.hh>
#include <seastar/util/short_streams.hh>
#include <seastar/util/string_utils.hh>

namespace seastar {
logger http_log("http");
namespace http {
namespace internal {

client_ref::client_ref(http::client* c) noexcept : _c(c) {
    _c->_nr_connections++;
}

client_ref::~client_ref() {
    if (_c != nullptr) {
        _c->_nr_connections--;
        _c->_wait_con.broadcast();
    }
}

}

// A pooled connection outlives the request that opened it, so the shutdown
// waiter must not bind to the caller's scheduling group, which may be destroyed.
static future<> wait_input_shutdown_in_default_group(connected_socket& fd, shared_ptr<connection> me) {
    auto* sg = seastar::internal::current_scheduling_group_ptr();
    auto prev = std::exchange(*sg, default_scheduling_group());
    auto restore = defer([sg, prev] () noexcept { *sg = prev; });
    return fd.wait_input_shutdown().finally([me = std::move(me)] {});
}

// A body given as a string is written in pieces of at most this size, and one that fits in a piece is written
// at once. A socket usually takes in this much before a response could come back, so stopping a shorter body
// would save little, and a piece this large makes writing in pieces cost little more than writing at once.
static constexpr size_t content_piece_size = 128 * 1024;

// Writes a body given as a string in pieces, so that sending a large body can stop once the server has
// answered. The stream, the body and the flag belong to the connection and the request, which outlive the
// write, as the connection waits for it.
static future<> write_in_pieces(output_stream<char>& out, const sstring& content, const bool& stop) {
    for (size_t written = 0; written < content.size(); written += content_piece_size) {
        if (stop) {
            co_await coroutine::return_exception_ptr(internal::make_body_stopped_error());
        }
        co_await out.write(content.data() + written, std::min(content.size() - written, content_piece_size));
    }
}

connection::connection(connected_socket&& fd, internal::client_ref cr)
        : _fd(std::move(fd))
        , _read_buf(_fd.input())
        , _write_buf(_fd.output())
        , _closed(wait_input_shutdown_in_default_group(_fd, shared_from_this()))
        , _ref(std::move(cr))
{
}

future<> connection::write_body(const request& req) {
    if (req.body_writer) {
        if (req.content_length != 0) {
            return req.body_writer(internal::make_http_content_length_output_stream(_write_buf, req.content_length, req._bytes_written, &_stop_body)).then([&req] {
                if (req.content_length == req._bytes_written) {
                    return make_ready_future<>();
                } else {
                    return make_exception_future<>(std::runtime_error(format("partial request body write, need {} sent {}", req.content_length, req._bytes_written)));
                }
            });
        }
        return req.body_writer(internal::make_http_chunked_output_stream(_write_buf, &_stop_body)).then([this] {
            if (_stop_body) {
                return make_exception_future<>(internal::make_body_stopped_error());
            }
            return _write_buf.write("0\r\n\r\n");
        });
    } else if (auto& c = internal::deprecated_content(req); !c.empty()) {
        // A body that fits in one piece, as most do, is written without the loop, which allocates.
        if (c.size() <= content_piece_size) {
            if (_stop_body) {
                return make_exception_future<>(internal::make_body_stopped_error());
            }
            return _write_buf.write(c);
        }
        return write_in_pieces(_write_buf, c, _stop_body);
    } else {
        return make_ready_future<>();
    }
}

// Whether a response is an interim one, after which the final response follows on the connection. A 101
// Switching Protocols isn't: the connection is no longer HTTP/1.1 after it.
static bool is_interim(const reply& rep) {
    return reply::classify_status(rep._status) == reply::status_class::informational
            && rep._status != reply::status_type::switching_protocols;
}

future<connection::reply_ptr> connection::maybe_wait_for_continue(const request& req) {
    if (req.get_header("Expect") == "") {
        return make_ready_future<reply_ptr>(nullptr);
    }
    return _write_buf.flush().then([this] {
        return recv_reply(skip::interim_but_continue);
    }).then([] (reply_ptr rep) {
        if (rep->_status == reply::status_type::continue_) {
            return reply_ptr();
        }
        return rep;
    });
}

static void validate_request(const request& req) {
    if (req._version.empty()) {
        throw std::runtime_error("HTTP version not set");
    }
    if (req.content_length != 0 && !req.body_writer && internal::deprecated_content(req).empty()) {
        throw std::runtime_error("Request body writer not set and content is empty");
    }
}

future<> connection::send_request_head(const request& req) {
    return _write_buf.write(req.request_line()).then([this, &req] {
        return req.write_request_headers(_write_buf).then([this] {
            return _write_buf.write("\r\n", 2);
        });
    });
}

future<connection::reply_ptr> connection::recv_reply(skip what, bool in_skip_loop) {
    http_response_parser parser;
    return do_with(std::move(parser), [this, what, in_skip_loop] (auto& parser) {
        parser.init();
        return _read_buf.consume(parser).then([this, &parser, what, in_skip_loop] {
            if (parser.eof()) {
                http_log.trace("Parsing response EOFed");
                throw std::system_error(ECONNABORTED, std::system_category());
            }
            if (parser.failed()) {
                http_log.trace("Parsing response failed");
                throw httpd::response_parsing_exception(format("Invalid http server response. Reason: {}", parser.error_message()));
            }

            auto resp = parser.get_parsed_response();
            // Also a response that is skipped below may close the connection (RFC 9112 section 9.6).
            if ((resp->_version != "1.1") || seastar::internal::case_insensitive_cmp()(resp->get_header("Connection"), "close")) {
                _persistent = false;
            }
            // RFC 9110 section 15.2: a client must be able to parse a 1xx response it did not expect, and ignore it.
            bool skipped = is_interim(*resp) && (what == skip::interim
                    || (what == skip::interim_but_continue && resp->_status != reply::status_type::continue_));
            if (skipped) {
                // Only a skipped response leads into a loop, which reads the ones after it, so that a server sending
                // many doesn't nest the reads. The usual response, not skipped, costs no coroutine.
                return in_skip_loop ? make_ready_future<reply_ptr>(nullptr) : recv_past_skipped(what);
            }
            sstring length_header = resp->get_header("Content-Length");
            resp->content_length = strtol(length_header.c_str(), nullptr, 10);
            // The connection no longer speaks HTTP/1.1 after a 101 Switching Protocols.
            if (resp->_status == reply::status_type::switching_protocols) {
                _persistent = false;
                _no_more_requests = "it switched protocols";
            }
            return make_ready_future<reply_ptr>(std::move(resp));
        });
    });
}

future<connection::reply_ptr> connection::recv_past_skipped(skip what) {
    for (;;) {
        auto rep = co_await recv_reply(what, true);
        if (rep) {
            co_return rep;
        }
    }
}

future<connection::reply_ptr> connection::recv_final_reply() {
    return recv_reply(skip::interim);
}

future<connection::reply_ptr> connection::do_make_request(const request& req) {
    if (_no_more_requests) {
        return make_exception_future<reply_ptr>(std::runtime_error(format("the connection can't carry another request: {}", _no_more_requests)));
    }
    return send_request_head(req).then([this, &req] {
        return maybe_wait_for_continue(req).then([this, &req] (reply_ptr cont) {
            if (cont) {
                return make_ready_future<reply_ptr>(std::move(cont));
            }

            return write_body(req).then([this] {
                return _write_buf.flush().then([this] {
                    return recv_final_reply();
                });
            });
        });
    });
}

future<reply> connection::make_request(request req) {
    try {
        validate_request(req);
    } catch (...) {
        return current_exception_as_future<reply>();
    }
    return do_with(std::move(req), [this] (auto& req) {
        return do_make_request(req).then([] (reply_ptr rep) {
            return make_ready_future<reply>(std::move(*rep));
        });
    });
}

input_stream<char> connection::in(reply& rep) {
    if (seastar::internal::case_insensitive_cmp()(rep.get_header("Transfer-Encoding"), "chunked")) {
        return input_stream<char>(data_source(std::make_unique<httpd::internal::chunked_source_impl>(_read_buf, rep.chunk_extensions, rep.trailing_headers, rep.left_content_length)));
    }

    return input_stream<char>(data_source(std::make_unique<httpd::internal::content_length_source_impl>(_read_buf, rep.content_length, rep.left_content_length)));
}

void connection::shutdown() noexcept {
    _persistent = false;
    _fd.shutdown_input();
}

future<> connection::close() noexcept {
    // #2661. At least output stream close can fail with exception, because
    // the stream will do a flush. If connection never managed to send data, we
    // will throw again here. Need to suppress these exceptions.
    return when_all(_read_buf.close().handle_exception([](auto&&){}), _write_buf.close().handle_exception([](auto&&){})).discard_result().then([this] {
        auto la = _fd.local_address();
        return std::move(_closed).then([la = std::move(la)] {
            http_log.trace("destroyed connection {}", la);
        });
    });
}

client::client(socket_address addr)
        : client(std::make_unique<basic_connection_factory>(std::move(addr)))
{
}

client::client(socket_address addr, shared_ptr<tls::certificate_credentials> creds, sstring host)
        : client(std::make_unique<tls_connection_factory>(std::move(addr), std::move(creds), std::move(host)))
{
}

static std::unique_ptr<retry_strategy> get_strategy(client::retry_requests retry) {
    if (retry == client::retry_requests::no) {
        return std::make_unique<no_retry_strategy>();
    }
    return std::make_unique<default_retry_strategy>();
}

client::client(std::unique_ptr<connection_factory> f, unsigned max_connections, retry_requests retry, size_t max_bytes_to_drain) : client(
    std::move(f),
    max_connections,
    max_bytes_to_drain,
    get_strategy(retry)) {
}

client::client(std::unique_ptr<connection_factory> f, unsigned max_connections, size_t max_bytes_to_drain, std::unique_ptr<retry_strategy>&& retry_strategy)
        : _new_connections(std::move(f))
        , _max_connections(max_connections)
        , _max_bytes_to_drain(max_bytes_to_drain)
        , _retry_strategy(std::move(retry_strategy))
{
    assert(_retry_strategy);
}

future<client::connection_ptr> client::get_connection(abort_source* as) {
    if (!_pool.empty()) {
        connection_ptr con = _pool.front().shared_from_this();
        _pool.pop_front();
        http_log.trace("pop http connection {} from pool", con->_fd.local_address());
        return make_ready_future<connection_ptr>(con);
    }

    if (_nr_connections >= _max_connections) {
        auto sub = as ? as->subscribe([this] () noexcept { _wait_con.broadcast(); }) : std::nullopt;
        _requests_queued++;
        return _wait_con.wait().then([this, as, sub = std::move(sub)] {
            _requests_queued--;
            if (as != nullptr && as->abort_requested()) {
                return make_exception_future<client::connection_ptr>(as->abort_requested_exception_ptr());
            }
            return get_connection(as);
        });
    }

    _requests_queued.checkpoint();
    return make_connection(as);
}

future<client::connection_ptr> client::make_connection(abort_source* as) {
    _total_new_connections++;
    return _new_connections->make(as).then([cr = internal::client_ref(this)] (connected_socket cs) mutable {
        http_log.trace("created new http connection {}", cs.local_address());
        auto con = seastar::make_shared<connection>(std::move(cs), std::move(cr));
        return make_ready_future<connection_ptr>(std::move(con));
    });
}

future<> client::put_connection(connection_ptr con) {
    if (con->_persistent && (_nr_connections <= _max_connections)) {
        http_log.trace("push http connection {} to pool", con->_fd.local_address());
        _pool.push_back(*con);
        _wait_con.signal();
        return make_ready_future<>();
    }

    http_log.trace("dropping connection {}", con->_fd.local_address());
    return con->close().finally([con] {});
}

future<> client::shrink_connections() {
    if (_nr_connections <= _max_connections) {
        return make_ready_future<>();
    }

    if (!_pool.empty()) {
        connection_ptr con = _pool.front().shared_from_this();
        _pool.pop_front();
        return con->close().finally([this, con] {
            return shrink_connections();
        });
    }

    return _wait_con.wait().then([this] {
        return shrink_connections();
    });
}

future<> client::set_maximum_connections(unsigned nr) {
    if (nr > _max_connections) {
        _max_connections = nr;
        _wait_con.broadcast();
        return make_ready_future<>();
    }

    _max_connections = nr;
    return shrink_connections();
}

template <std::invocable<connection&> Fn>
auto client::with_connection(Fn&& fn, abort_source* as) {
    return get_connection(as).then([this, fn = std::move(fn)] (connection_ptr con) mutable {
        return fn(*con).finally([this, con = std::move(con)] () mutable {
            return put_connection(std::move(con));
        });
    });
}

template <typename Fn>
requires std::invocable<Fn, connection&>
auto client::with_new_connection(Fn&& fn, abort_source* as) {
    return make_connection(as).then([this, fn = std::move(fn)] (connection_ptr con) mutable {
        return fn(*con).finally([this, con = std::move(con)] () mutable {
            return put_connection(std::move(con));
        });
    });
}

future<> client::make_request(request&& req, reply_handler&& handle, std::optional<reply::status_type>&& expected, abort_source* as) {
    return do_with(std::move(req), std::move(handle), [this, expected, as](const request& req, reply_handler& handle) mutable {
        return make_request(req, handle, expected, as);
    });
}

future<> client::make_request(request&& req, reply_handler&& handle, const retry_strategy& strategy, std::optional<reply::status_type>&& expected, abort_source* as) {
    return do_with(std::move(req), std::move(handle), [this, &strategy, expected, as](const request& req, reply_handler& handle) mutable {
        return make_request(req, handle, strategy, expected, as);
    });
}

future<> client::make_request(const request& req, reply_handler& handle, std::optional<reply::status_type> expected, abort_source* as) {
    return make_request(req, handle, *_retry_strategy, expected, as);
}

future<> client::maybe_retry_request(std::exception_ptr ex,
                                     unsigned retry_count,
                                     httpd::operation_type method,
                                     const request& req,
                                     reply_handler& handle,
                                     const retry_strategy& strategy,
                                     std::optional<reply::status_type> expected,
                                     abort_source* as) {
    return strategy.should_retry(ex, retry_count).then([this, ex = std::move(ex), retry_count, method, &req, &handle, &strategy, as, expected](bool retry) mutable {
        if (!retry) {
            return make_exception_future<>(std::move(ex));
        }
        ++_http_stats[method].retries;
        return with_new_connection([this, &req, &handle, as, expected](connection& con) {
                                       return do_make_request(con, req, handle, as, expected);
                                   },
                                   as).handle_exception([this, retry_count, method, &req, &handle, &strategy, as, expected](std::exception_ptr ex) {
            return maybe_retry_request(std::move(ex), retry_count + 1, method, req, handle, strategy, expected, as);
        });
    });
}

future<> client::make_request(const request& req, reply_handler& handle, const retry_strategy& strategy, std::optional<reply::status_type> expected, abort_source* as) {
    if (as && as->abort_requested()) {
        return make_exception_future(as->abort_requested_exception_ptr());
    }
    try {
        validate_request(req);
    } catch (...) {
        return current_exception_as_future();
    }
    auto method = httpd::str2type(req._method);
    ++_http_stats[method].ops;
    auto start = lowres_clock::now();
    return with_connection([this, &req, &handle, as, expected] (connection& con) {
        return do_make_request(con, req, handle, as, expected);
    }, as).handle_exception([this, method, &req, &handle, &strategy, as, expected] (std::exception_ptr ex) {
        if (as && as->abort_requested()) {
            return make_exception_future<>(as->abort_requested_exception_ptr());
        }
        return maybe_retry_request(std::move(ex), 0, method, req, handle, strategy, expected, as);
    }).finally([this, method, start] {
        _http_stats[method].latency += std::chrono::duration<double>(lowres_clock::now() - start);
    });
}

class skip_body_source : public data_source_impl {
public:
    skip_body_source(reply& rep) {
        // nothing to consume here
        rep.left_content_length = 0;
        http_log.trace("Skipping bodyless reply");
    }

    virtual future<temporary_buffer<char>> skip(uint64_t n) override {
        return make_ready_future<temporary_buffer<char>>();
    }

    virtual future<temporary_buffer<char>> get() override {
        return make_ready_future<temporary_buffer<char>>();
    }
};

// RFC 9110 6.4.1 and 15.4.5: a 1xx, a 204 and a 304 carry no body whatever
// Content-Length says, and neither does the answer to a HEAD. Reading one would
// take the bytes of the next reply on the connection for this one's body.
static input_stream<char> make_body_stream(connection& con, const request& req, reply& rep) {
    if (req._method == "HEAD" || reply::classify_status(rep._status) == reply::status_class::informational
            || rep._status == reply::status_type::no_content || rep._status == reply::status_type::not_modified) {
        return input_stream<char>(data_source(std::make_unique<skip_body_source>(rep)));
    }
    return con.in(rep);
}

future<> client::do_make_request(connection& con, const request& req, reply_handler& handle, abort_source* as, std::optional<reply::status_type> expected) {
    auto sub = as ? as->subscribe([&con] () noexcept { con.shutdown(); }) : std::nullopt;
    return con.do_make_request(req).then([this, &con, &req, &handle, expected] (connection::reply_ptr reply) mutable {
        auto& rep = *reply;
        if (expected.has_value() && rep._status != expected.value()) {
            if (!http_log.is_enabled(log_level::debug)) {
                return make_exception_future<>(httpd::unexpected_status_error(rep._status));
            }

            return do_with(make_body_stream(con, req, rep), [reply = std::move(reply)] (auto& in) mutable {
                return util::read_entire_stream_contiguous(in).then([reply = std::move(reply)] (auto message) {
                    http_log.debug("request finished with {}: {}", reply->_status, message);
                    return make_exception_future<>(httpd::unexpected_status_error(reply->_status));
                });
            });
        }

        auto in = make_body_stream(con, req, rep);
        return handle(rep, std::move(in)).then([this, reply = std::move(reply), &con] {
            if (reply->left_content_length > 0) {
                auto bytes_left = reply->left_content_length;
                /*
                 * Reply with known body size (content_length_source_impl) tracks this counter
                 * carefully and sets it with the exact number of bytes left to be read. If this
                 * value is low enough, it's cheaper to read the body up to the end and instantly
                 * discard it rather than to close the connection and establish a new one for
                 * next request.
                 *
                 * Reply with "dynamic" body (chunked_source_impl) will set this counter to zero
                 * after reading all body contents, otherwise it will be set to maximum uint64_t
                 * value, so the below check will be false in this case.
                 *
                 * The "HEAD" reply doesn't have body and will report zero left bytes.
                 */
                if (bytes_left <= _max_bytes_to_drain) {
                    http_log.trace("content was not fully consumed, {} bytes were left behind, skipping and returning the connection to the pool", bytes_left);
                    return con._read_buf.skip(bytes_left);
                }
                http_log.trace("content was not fully consumed, content length is {} but {} left, will close the connection",
                               reply->content_length,
                               reply->left_content_length);
                con._persistent = false;
            }
            return make_ready_future<>();
        });
    }).handle_exception([&con] (auto ex) mutable {
        con._persistent = false;
        return make_exception_future<>(std::move(ex));
    }).finally([sub = std::move(sub)] {});
}

future<> client::close() noexcept {
    if (_pool.empty()) {
        return _new_connections->close();
    }

    connection_ptr con = _pool.front().shared_from_this();
    _pool.pop_front();
    http_log.trace("closing connection {}", con->_fd.local_address());
    return con->close().then([this, con] {
        return close();
    });
}

} // http namespace
} // seastar namespace
