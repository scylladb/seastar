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
#include <charconv>
#include <concepts>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <utility>

#include <seastar/core/coroutine.hh>
#include <seastar/core/loop.hh>
#include <seastar/core/when_all.hh>
#include <seastar/coroutine/as_future.hh>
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
future<> connection::wait_input_shutdown_in_default_group(connected_socket& fd, shared_ptr<connection> me) {
    auto* sg = seastar::internal::current_scheduling_group_ptr();
    auto prev = std::exchange(*sg, default_scheduling_group());
    auto restore = defer([sg, prev] () noexcept { *sg = prev; });
    // A connection the peer shut down while it was in use must not go back to the pool:
    // this was its last owner there, so it would be destroyed without being closed.
    return fd.wait_input_shutdown().finally([me = std::move(me)] {
        me->_persistent = false;
    });
}

// A body given as a string is written in pieces of at most this size, and one that fits in a piece is written
// at once. A socket usually takes in this much before a response could come back, so stopping a shorter body
// would save little, and a piece this large makes writing in pieces cost little more than writing at once.
static constexpr size_t content_piece_size = 128 * 1024;

// Writes a body given as a string in pieces, so that sending a large body can stop once the server has
// answered. Sets `broken` when a write fails because the server reset or closed the connection. The stream, the
// body and the flags belong to the connection and the request, which outlive the write, as the connection waits
// for it.
static future<> write_in_pieces(output_stream<char>& out, const sstring& content, const bool& stop, bool& broken) {
    for (size_t written = 0; written < content.size(); written += content_piece_size) {
        if (stop) {
            co_await coroutine::return_exception_ptr(internal::make_body_stopped_error());
        }
        auto piece = std::min(content.size() - written, content_piece_size);
        co_await internal::note_broken_connection(out.write(content.data() + written, piece), &broken);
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
            return req.body_writer(internal::make_http_content_length_output_stream(_write_buf, req.content_length, req._bytes_written, &_stop_body, &_connection_broken)).then([this, &req] {
                if (req.content_length == req._bytes_written) {
                    return make_ready_future<>();
                } else if (_stop_body) {
                    // A body writer that let a stopped write go and returned reports the stop, as for a chunked
                    // body, rather than a body shorter than its length.
                    return make_exception_future<>(internal::make_body_stopped_error());
                } else {
                    return make_exception_future<>(std::runtime_error(format("partial request body write, need {} sent {}", req.content_length, req._bytes_written)));
                }
            });
        }
        return req.body_writer(internal::make_http_chunked_output_stream(_write_buf, &_stop_body, &_connection_broken)).then([this] {
            if (_stop_body) {
                return make_exception_future<>(internal::make_body_stopped_error());
            }
            return internal::note_broken_connection(_write_buf.write("0\r\n\r\n"), &_connection_broken);
        });
    } else if (auto& c = internal::deprecated_content(req); !c.empty()) {
        // A body that fits in one piece doesn't come here: do_make_request() writes it at once.
        return write_in_pieces(_write_buf, c, _stop_body, _connection_broken);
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
    }).then([this] (reply_ptr rep) {
        if (rep->_status == reply::status_type::continue_) {
            return reply_ptr();
        }
        // The request body is never sent, and the server may still be waiting to read it.
        _persistent = false;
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

// RFC 9110 6.4.1 and 15.4.5: a 1xx, a 204 and a 304 carry no body whatever
// Content-Length says.
static bool reply_status_has_no_body(reply::status_type status) {
    return reply::classify_status(status) == reply::status_class::informational
            || status == reply::status_type::no_content || status == reply::status_type::not_modified;
}

// RFC 9110 8.6 and RFC 9112 6.3: each value is 1*DIGIT, and repeated field lines arrive
// joined with commas, a list that is valid when all its values are the same number.
// Spaces and tabs around the commas and empty elements are allowed (RFC 9110 5.6.1).
static std::optional<size_t> parse_content_length(std::string_view v) {
    auto is_space_or_tab = [] (char c) { return c == ' ' || c == '\t'; };
    const char* p = v.data();
    const char* const end = v.data() + v.size();
    std::optional<size_t> length;
    while (true) {
        while (p != end && is_space_or_tab(*p)) {
            ++p;
        }
        if (p != end && *p != ',') {
            size_t n;
            auto [ptr, ec] = std::from_chars(p, end, n);
            if (ec != std::errc() || (length && *length != n)) {
                return std::nullopt;
            }
            length = n;
            p = ptr;
            while (p != end && is_space_or_tab(*p)) {
                ++p;
            }
        }
        if (p == end) {
            return length;
        }
        if (*p != ',') {
            return std::nullopt;
        }
        ++p;
    }
}

// RFC 9112 6.3: a body is chunked-framed when chunked is the final transfer coding,
// whatever codings precede it; those are left for the handler to decode.
static bool transfer_coding_ends_with_chunked(std::string_view v) {
    auto is_space_or_tab = [] (char c) { return c == ' ' || c == '\t'; };
    while (!v.empty()) {
        auto comma = v.rfind(',');
        auto last = comma == std::string_view::npos ? v : v.substr(comma + 1);
        while (!last.empty() && is_space_or_tab(last.front())) {
            last.remove_prefix(1);
        }
        while (!last.empty() && is_space_or_tab(last.back())) {
            last.remove_suffix(1);
        }
        if (!last.empty()) {
            return seastar::internal::case_insensitive_cmp()(sstring(last), "chunked");
        }
        v = comma == std::string_view::npos ? std::string_view() : v.substr(0, comma);
    }
    return false;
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
            if (auto it = resp->_headers.find("Content-Length"); it != resp->_headers.end()) {
                if (auto length = parse_content_length(it->second)) {
                    resp->content_length = *length;
                } else if (!reply_status_has_no_body(resp->_status)) {
                    // RFC 9112 6.3: the framing is invalid, so the connection cannot be read on.
                    // A bodiless reply is framed without it, so there it is only ignored.
                    throw httpd::response_parsing_exception(format("Invalid Content-Length in http server response: {}", it->second));
                }
            }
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

void connection::mark_body_not_sent_whole() noexcept {
    _persistent = false;
    _body_cut = true;
    // The server would take another request for the rest of the body. A 101 has already given its own reason.
    if (!_no_more_requests) {
        _no_more_requests = "the body of an earlier request was not sent whole";
    }
}

static bool is_error(const reply& rep) {
    auto status_class = reply::classify_status(rep._status);
    return status_class == reply::status_class::client_error || status_class == reply::status_class::server_error;
}

future<connection::reply_ptr> connection::send_body_and_recv_reply(const request& req) {
    // RFC 9112 section 9.5: a client sending a body watches for a response while it sends it. A server that
    // rejects a request, for example because its body is too large, may answer before it has read the body.
    // Then the rest of the body is not sent: it would be discarded, or, if the server closes the connection,
    // sending it fails and the response may be lost with the connection.
    bool body_written = false;
    auto reply = recv_final_reply().then_wrapped([this, &body_written] (future<reply_ptr> f) {
        if (f.failed()) {
            // No response can come any more, as after an abort, so the rest of the body is not sent either.
            _stop_body = true;
            return f;
        }
        auto rep = f.get();
        // An error says the server doesn't want the rest of the body. Any other response may come from a server
        // that answers while it still reads the body, which is then sent whole. A server that answers before it
        // has read the whole body says whether it will read the rest or close the connection (RFC 9110 section
        // 10.1.1), so the connection is reused as after any other response, unless the body was not sent whole.
        if (!body_written && is_error(*rep)) {
            // Fails the next write of the body. The connection is not shut down for that: a TLS session would
            // stop reading as well, and the body of the response is still to be read.
            _stop_body = true;
        }
        return make_ready_future<reply_ptr>(std::move(rep));
    });
    // A body writer that throws must not end this function before the reading, which refers to its variables.
    auto written = co_await coroutine::as_future(futurize_invoke([this, &req] {
        return write_body(req);
    }).then([this] {
        return internal::note_broken_connection(_write_buf.flush(), &_connection_broken);
    }));
    // The whole body is now with the connection, though flushes are batched and it may not have left yet: a
    // response read from now on has nothing left to stop.
    body_written = true;
    if (!written.failed()) {
        co_return co_await std::move(reply);
    }
    mark_body_not_sent_whole();
    auto write_error = written.get_exception();
    // Reading failed first and stopped the body, so its error tells why the write failed, whatever the body
    // writer made of the stopped write. A server that closes a kept-alive connection just as the next request
    // starts on it makes the read fail at once, with an error that a retry strategy retries. The failure is
    // already in `reply`: the continuation above that stops the body returns a ready future.
    if (reply.failed()) {
        co_return coroutine::exception(reply.get_exception());
    }
    // When the server reset or closed the connection, reading ends by itself, so it goes on: an error response
    // that came before the failure is still returned, not the write error. Otherwise, as when the body writer
    // failed on its own, for example because its source connection broke, the connection may stay open and a
    // response might never come, so reading stops unless the response has arrived.
    bool input_shut = !reply.available() && !_connection_broken;
    if (input_shut) {
        _fd.shutdown_input();
    }
    auto replied = co_await coroutine::as_future(std::move(reply));
    if (replied.failed()) {
        replied.ignore_ready_future();
        co_return coroutine::exception(std::move(write_error));
    }
    auto rep = replied.get();
    // Only an error response explains a body that could not be sent whole. After any other, the server may
    // not have received all of it, so the error of the write is returned, as is a body writer's error of its
    // own. So it is after a response parsed just as the write failed, before reading was stopped above: its
    // body may no longer be readable, and the write failed first as the client saw it.
    if (input_shut || !is_error(*rep)) {
        co_return coroutine::exception(std::move(write_error));
    }
    co_return rep;
}

future<connection::reply_ptr> connection::do_make_request(const request& req) {
    if (_no_more_requests) {
        return make_exception_future<reply_ptr>(std::runtime_error(format("the connection can't carry another request: {}", _no_more_requests)));
    }
    // An earlier request may have left the body flags set even though its body was sent whole: an error response
    // that came after its body writer had finished, but before the final flush. They are cleared before the head
    // is sent, so that an abort from then on, also while the head is being sent, stops the body.
    _stop_body = false;
    _connection_broken = false;
    return send_request_head(req).then([this, &req] {
        return maybe_wait_for_continue(req).then([this, &req] (reply_ptr cont) {
            bool has_body = req.body_writer || !internal::deprecated_content(req).empty();
            if (cont) {
                if (has_body) {
                    // The response came instead of 100 Continue, so the body was not sent, and the server may
                    // still expect it. Unlike after an early error in the middle of the body, it isn't sent even
                    // when it is short, and a connection used directly refuses another request, which the server
                    // could take for the body.
                    mark_body_not_sent_whole();
                }
                return make_ready_future<reply_ptr>(std::move(cont));
            }
            auto& c = internal::deprecated_content(req);
            if (req.body_writer || c.size() > content_piece_size) {
                return send_body_and_recv_reply(req);
            }
            // A body given as a string that fits in one piece, as most do, is written at once, so nothing of it
            // would be left to stop once a response comes. Its response is read after it, as for a request
            // without a body, which saves watching for the response while sending. A server that answers early
            // and closes the connection before the body has left makes the write fail, and the write error is
            // returned instead of the response, as before.
            auto written = c.empty() ? _write_buf.flush() : _write_buf.write(c).then([this] {
                return _write_buf.flush();
            });
            return written.then_wrapped([this, has_body] (future<> f) {
                if (f.failed()) {
                    if (has_body) {
                        mark_body_not_sent_whole();
                    }
                    return make_exception_future<reply_ptr>(f.get_exception());
                }
                return recv_final_reply();
            });
        });
    }).handle_exception([this] (std::exception_ptr ex) {
        _persistent = false;
        return make_exception_future<reply_ptr>(std::move(ex));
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

namespace {

// A body read that failed leaves the stream somewhere inside the body, with nothing to
// tell where the next reply starts, so the connection cannot be reused.
class failure_drops_connection_source : public data_source_impl {
    data_source _src;
    bool& _persistent;

    future<temporary_buffer<char>> watch(future<temporary_buffer<char>> f) {
        return f.handle_exception([this] (std::exception_ptr ex) {
            _persistent = false;
            return make_exception_future<temporary_buffer<char>>(std::move(ex));
        });
    }
public:
    failure_drops_connection_source(std::unique_ptr<data_source_impl> src, bool& persistent)
        : _src(std::move(src)), _persistent(persistent) {}
    future<temporary_buffer<char>> get() override {
        return watch(_src.get());
    }
    future<temporary_buffer<char>> skip(uint64_t n) override {
        return watch(_src.skip(n));
    }
    future<> close() override {
        return _src.close();
    }
};

}

input_stream<char> connection::in(reply& rep) {
    std::unique_ptr<data_source_impl> src;
    if (transfer_coding_ends_with_chunked(rep.get_header("Transfer-Encoding"))) {
        src = std::make_unique<httpd::internal::chunked_source_impl>(_read_buf, rep.chunk_extensions, rep.trailing_headers, rep.left_content_length);
    } else {
        src = std::make_unique<httpd::internal::content_length_source_impl>(_read_buf, rep.content_length, rep.left_content_length);
    }
    return input_stream<char>(data_source(std::make_unique<failure_drops_connection_source>(std::move(src), _persistent)));
}

void connection::shutdown() noexcept {
    _persistent = false;
    // Stops the body even when a response has already arrived and no failing read would stop it.
    _stop_body = true;
    _fd.shutdown_input();
    // On plain TCP over the POSIX stack, also ends a write of the body that waits for a server which neither
    // reads nor closes; the native stack waits for the queued data to be acknowledged first. Over TLS, shutting
    // the input down has already closed the session, which ends such a write once its bye timeout has passed.
    // After an abort, the response isn't read any more, so nothing is left to keep the output for.
    _fd.shutdown_output();
}

future<> connection::close() noexcept {
    // A body that was not sent whole may have left some of it in the output buffer, which closing would flush,
    // to a server that may have stopped reading. Shutting the output down first makes that flush fail at once
    // on plain TCP over the POSIX stack, and over TLS once the session's bye timeout has passed.
    if (_body_cut) {
        _fd.shutdown_output();
    }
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
            if (as) {
                as->check();
            }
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

// Neither a bodiless status nor the answer to a HEAD has a body. Reading one would take
// the bytes of the next reply on the connection for this one's body.
input_stream<char> client::make_body_stream(connection& con, const request& req, reply& rep) {
    if (req._method == "HEAD" || reply_status_has_no_body(rep._status)) {
        if (reply::classify_status(rep._status) == reply::status_class::informational) {
            // An interim reply: the final one still follows it on this connection.
            con._persistent = false;
        }
        return input_stream<char>(data_source(std::make_unique<skip_body_source>(rep)));
    }
    auto te = rep._headers.find("Transfer-Encoding");
    bool chunked = te != rep._headers.end() && transfer_coding_ends_with_chunked(te->second);
    if (!chunked && (te != rep._headers.end() || !rep._headers.contains("Content-Length"))) {
        // A transfer coding without chunked last, or no framing at all: the body ends where
        // the connection does (RFC 9112 6.3), so no reply can follow it.
        con._persistent = false;
        return input_stream<char>(data_source(std::make_unique<httpd::internal::close_delimited_source_impl>(con._read_buf)));
    }
    return con.in(rep);
}

future<> client::do_make_request(connection& con, const request& req, reply_handler& handle, abort_source* as, std::optional<reply::status_type> expected) {
    // A pooled connection can be handed over after an abort, and subscribing to an abort
    // source that has already fired does nothing, so the request would still be sent.
    if (as && as->abort_requested()) {
        return make_exception_future<>(as->abort_requested_exception_ptr());
    }
    auto sub = as ? as->subscribe([&con] () noexcept { con.shutdown(); }) : std::nullopt;
    return con.do_make_request(req).then([this, &con, &req, &handle, expected, as] (connection::reply_ptr reply) mutable {
        // An abort that came while the body was being sent wins over a response read meanwhile.
        if (as && as->abort_requested()) {
            return make_exception_future<>(as->abort_requested_exception_ptr());
        }
        auto& rep = *reply;
        // A handler may also throw instead of returning a failed future, and that must
        // reach drain_reply() as well, or the connection goes back to the pool mid-body.
        auto handled = futurize_invoke([&con, &req, &handle, &rep, expected] () -> future<> {
            if (expected.has_value() && rep._status != expected.value()) {
                // Not read, only made so the reply knows how much of the body is left.
                auto in = make_body_stream(con, req, rep);
                return make_exception_future<>(httpd::unexpected_status_error(rep._status));
            }
            return handle(rep, make_body_stream(con, req, rep));
        });
        return handled.then_wrapped([this, reply = std::move(reply), &con] (future<> f) {
            return drain_reply(con, *reply, f.failed() ? f.get_exception() : std::exception_ptr{});
        });
    }).finally([sub = std::move(sub)] {});
}

// Skips what the handler left of the reply body, so that the connection can be reused, or closes
// the connection when that is too much. Then resolves with the handler's outcome, ex if it failed.
future<> client::drain_reply(connection& con, const reply& rep, std::exception_ptr ex) const {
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
    auto bytes_left = rep.left_content_length;
    if (bytes_left == 0 || !con._persistent) {
        return ex ? make_exception_future<>(std::move(ex)) : make_ready_future();
    }
    if (bytes_left == std::numeric_limits<size_t>::max() || bytes_left > _max_bytes_to_drain) {
        http_log.trace("content was not fully consumed, content length is {} but {} left, will close the connection", rep.content_length, bytes_left);
        con._persistent = false;
        return ex ? make_exception_future<>(std::move(ex)) : make_ready_future();
    }
    http_log.trace("content was not fully consumed, {} bytes were left behind, skipping and returning the connection to the pool", bytes_left);
    return con._read_buf.skip(bytes_left).then_wrapped([&con, ex = std::move(ex)] (future<> skipped) mutable {
        if (skipped.failed()) {
            skipped.ignore_ready_future();
            con._persistent = false;
        }
        return ex ? make_exception_future<>(std::move(ex)) : make_ready_future();
    });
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
