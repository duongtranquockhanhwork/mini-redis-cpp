#pragma once

#include <concepts>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "util/buffer.hpp"

namespace mr {

using Args = std::span<const std::string_view>;

// Incremental parser for RESP requests (arrays of bulk strings) and for
// "inline" commands typed by hand over telnet.
//
// Input may arrive cut at any byte. The parser remembers how far it got, so a
// large command that arrives in many reads is still scanned only once.
// Arguments are views into the input buffer: nothing is copied until a command
// decides to store something.
class RespParser {
public:
    enum class Status { NeedMore, Ready, Error, Http };

    explicit RespParser(bool allowInline = true) : allowInline_(allowInline) {}

    Buffer& input() { return input_; }

    // Ready: args() holds one command, valid until the next call to next() or
    // write to input(). Error: the stream is unusable, see error(). Http: it is
    // not our protocol but a request from a browser, still complete in input().
    Status next();
    Args args() const { return args_; }
    // The same command as it was sent.
    std::string_view raw() const { return input_.view().substr(0, cursor_); }
    const std::string& error() const { return error_; }

    // Clients that still have to log in may only send small commands, so that
    // strangers cannot make the server buffer gigabytes.
    void allowLarge(bool yes) { allowLarge_ = yes; }

    // Total bytes of all commands before the current one.
    std::uint64_t consumedBytes() const { return consumed_; }

    static constexpr std::int64_t kMaxArgs = 1024 * 1024;
    static constexpr std::int64_t kMaxBulk = 512LL * 1024 * 1024;
    static constexpr std::size_t kMaxLine = 64 * 1024;

private:
    struct Slice {
        std::size_t offset;
        std::size_t length;
    };

    void finishPrevious();
    Status parseArray();
    Status parseInline();
    Status fail(std::string message);
    // Reads up to CRLF starting at cursor_.
    Status readLine(std::string_view& line);

    Buffer input_;
    bool allowInline_;
    bool allowLarge_ = true;
    // All positions are relative to the start of the current command, so they
    // survive the buffer moving its contents.
    std::size_t cursor_ = 0;
    std::int64_t argsLeft_ = -1;    // -1: array header not read yet
    std::int64_t bulkLength_ = -1;  // -1: bulk header not read yet
    std::vector<Slice> slices_;
    std::vector<std::string_view> args_;
    bool ready_ = false;
    std::uint64_t consumed_ = 0;
    std::string error_;
};

// Writes replies in the protocol version the client chose with HELLO. RESP3 has
// types that RESP2 lacks; for a RESP2 client a map becomes a flat array, a
// double becomes a string, and so on.
class ReplyWriter {
public:
    ReplyWriter(Buffer& out, bool resp3) : out_(out), resp3_(resp3) {}

    bool resp3() const { return resp3_; }

    void ok() { out_.append("+OK\r\n"); }
    void simple(std::string_view text);
    void error(std::string_view text);
    template <std::integral T>
    void integer(T value) {
        header(':', static_cast<std::int64_t>(value));
    }
    void bulk(std::string_view bytes);
    void number(double value);
    void null();
    void nullArray();                  // no result at all, e.g. a BLPOP that timed out
    void text(std::string_view text);  // for humans: INFO, CLIENT LIST

    // Only the header; the elements follow. A map counts pairs.
    void array(std::size_t size) { header('*', static_cast<std::int64_t>(size)); }
    void set(std::size_t size) { header(resp3_ ? '~' : '*', static_cast<std::int64_t>(size)); }
    void map(std::size_t pairs) {
        header(resp3_ ? '%' : '*', static_cast<std::int64_t>(resp3_ ? pairs : 2 * pairs));
    }
    void push(std::size_t size) { header(resp3_ ? '>' : '*', static_cast<std::int64_t>(size)); }

private:
    void header(char type, std::int64_t value);

    Buffer& out_;
    bool resp3_;
};

// Encodes a command the way a client would send it (also the AOF format).
void encodeCommand(Buffer& out, Args args);

}  // namespace mr
