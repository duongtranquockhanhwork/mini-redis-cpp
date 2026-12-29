#pragma once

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
    enum class Status { NeedMore, Ready, Error };

    explicit RespParser(bool allowInline = true) : allowInline_(allowInline) {}

    Buffer& input() { return input_; }

    // Ready: args() holds one command, valid until the next call to next() or
    // write to input(). Error: the stream is unusable, see error().
    Status next();
    Args args() const { return args_; }
    const std::string& error() const { return error_; }

    // Total bytes of all complete commands returned so far.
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

// Reply encoding.
namespace reply {
void simple(Buffer& out, std::string_view text);
void error(Buffer& out, std::string_view text);
void integer(Buffer& out, std::int64_t value);
void bulk(Buffer& out, std::string_view bytes);
void number(Buffer& out, double value);
void null(Buffer& out);
void nullArray(Buffer& out);
void array(Buffer& out, std::size_t size);
inline void ok(Buffer& out) { out.append("+OK\r\n"); }
}  // namespace reply

// Encodes a command the way a client would send it (also the AOF format).
void encodeCommand(Buffer& out, Args args);

}  // namespace mr
