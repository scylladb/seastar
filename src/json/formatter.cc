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


#include <cmath>
#include <algorithm>
#include <iomanip>
#include <ios>
#include <sstream>
#include <string_view>

#include <seastar/core/coroutine.hh>
#include <seastar/json/formatter.hh>
#include <seastar/json/json_elements.hh>

namespace seastar {

using namespace std;

namespace json {

sstring formatter::begin(state s) {
    switch (s) {
    case state::array: return "[";
    case state::map: return "{";
    default: return {};
    }
}

sstring formatter::end(state s) {
    switch (s) {
    case state::array: return "]";
    case state::map: return "}";
    default: return {};
    }
}

static inline bool is_control_char(char c) {
    return c >= 0 && c <= 0x1F;
}

static bool needs_escaping(const string_view& str) {
    return std::any_of(str.begin(), str.end(), [] (char c) {
        return is_control_char(c) || c == '"' || c == '\\';
    });
}

// Writes the string with json escapes, without the surrounding quotes.
static void write_escaped(ostream& oss, string_view str) {
    // Without this, a stream that fails to allocate drops the rest of the string.
    oss.exceptions(std::ios_base::badbit);
    oss << std::hex << std::uppercase << std::setfill('0');
    for (char c : str) {
        switch (c) {
        case '"':
            oss.put('\\').put('"');
            break;
        case '\\':
            oss.put('\\').put('\\');
            break;
        case '\b':
            oss.put('\\').put('b');
            break;
        case '\f':
            oss.put('\\').put('f');
            break;
        case '\n':
            oss.put('\\').put('n');
            break;
        case '\r':
            oss.put('\\').put('r');
            break;
        case '\t':
            oss.put('\\').put('t');
            break;
        default:
            if (is_control_char(c)) {
                oss.put('\\').put('u') << std::setw(4) << static_cast<int>(c);
            } else {
                oss.put(c);
            }
            break;
        }
    }
}

static sstring string_view_to_json(const string_view& str) {
    if (!needs_escaping(str)) {
        return seastar::format("\"{}\"", str);
    }

    ostringstream oss;
    oss.put('"');
    write_escaped(oss, str);
    oss.put('"');
    return oss.str();
}

sstring formatter::to_json(std::string_view str) {
    return string_view_to_json(str);
}

sstring formatter::to_json(const char* str) {
    return string_view_to_json(str);
}

sstring formatter::to_json(const char* str, size_t len) {
    return string_view_to_json(string_view{str, len});
}

sstring formatter::to_json(int n) {
    return to_string(n);
}

sstring formatter::to_json(unsigned n) {
    return to_string(n);
}

sstring formatter::to_json(long n) {
    return to_string(n);
}

sstring formatter::to_json(float f) {
    if (std::isinf(f)) {
        throw out_of_range("Infinite float value is not supported");
    } else if (std::isnan(f)) {
        throw invalid_argument("Invalid float value");
    }
    return to_sstring(f);
}

sstring formatter::to_json(double d) {
    if (std::isinf(d)) {
        throw out_of_range("Infinite double value is not supported");
    } else if (std::isnan(d)) {
        throw invalid_argument("Invalid double value");
    }
    return to_sstring(d);
}

sstring formatter::to_json(bool b) {
    return (b) ? "true" : "false";
}

sstring formatter::to_json(const date_time& d) {
    // use RFC3339/RFC8601 "internet format"
    // which is stipulated as mandatory for swagger
    // dates
    // Note that this assumes dates are in UTC timezone
    static constexpr const char* TIME_FORMAT = "%FT%TZ";

    char buff[50];
    sstring res = "\"";
    strftime(buff, 50, TIME_FORMAT, &d);
    res += buff;
    return res + "\"";
}

sstring formatter::to_json(const jsonable& obj) {
    return obj.to_json();
}

sstring formatter::to_json(const chunked_string& str) {
    ostringstream oss;
    oss.put('"');
    for (const auto& chunk : str.chunks()) {
        write_escaped(oss, string_view(chunk.get(), chunk.size()));
    }
    oss.put('"');
    return oss.str();
}

future<> formatter::write(output_stream<char>& s, chunked_string str) {
    // Escaping can make a piece 6 times larger (the \u00XX form), and the
    // caller chooses the size of a chunk, so limit how much is escaped and
    // written at once.
    static constexpr size_t max_piece_size = 8192;

    co_await s.write("\"");
    for (const auto& chunk : str.chunks()) {
        string_view rest(chunk.get(), chunk.size());
        while (!rest.empty()) {
            auto piece = rest.substr(0, max_piece_size);
            rest.remove_prefix(piece.size());
            if (!needs_escaping(piece)) {
                co_await s.write(piece.data(), piece.size());
            } else {
                ostringstream oss;
                write_escaped(oss, piece);
                co_await s.write(oss.str());
            }
        }
    }
    co_await s.write("\"");
}

sstring formatter::to_json(unsigned long l) {
    return to_string(l);
}

}

}
