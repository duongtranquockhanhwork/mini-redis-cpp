#include "net/resp.hpp"

#include <charconv>

#include "util/strings.hpp"

namespace mr {

RespParser::Status RespParser::fail(std::string message) {
    error_ = "Protocol error: " + std::move(message);
    return Status::Error;
}

void RespParser::finishPrevious() {
    if (!ready_) return;
    input_.consume(cursor_);
    consumed_ += cursor_;
    cursor_ = 0;
    argsLeft_ = -1;
    bulkLength_ = -1;
    slices_.clear();
    args_.clear();
    ready_ = false;
}

RespParser::Status RespParser::next() {
    if (!error_.empty()) return Status::Error;
    for (;;) {
        finishPrevious();
        if (input_.empty()) return Status::NeedMore;
        Status status;
        if (*input_.data() == '*') {
            status = parseArray();
        } else if (allowInline_) {
            status = parseInline();
        } else {
            status = fail("expected '*'");
        }
        if (status != Status::Ready) return status;
        ready_ = true;
        if (slices_.empty()) continue;  // blank line or empty array
        const char* base = input_.data();
        for (const Slice& slice : slices_) args_.emplace_back(base + slice.offset, slice.length);
        return Status::Ready;
    }
}

RespParser::Status RespParser::readLine(std::string_view& line) {
    const std::string_view rest = input_.view().substr(cursor_);
    const std::size_t end = rest.find('\n');
    if (end == std::string_view::npos) {
        return rest.size() > kMaxLine ? fail("too big line") : Status::NeedMore;
    }
    if (end == 0 || rest[end - 1] != '\r') return fail("expected CRLF");
    line = rest.substr(0, end - 1);
    cursor_ += end + 1;
    return Status::Ready;
}

RespParser::Status RespParser::parseArray() {
    std::string_view line;
    if (argsLeft_ < 0) {
        if (const Status s = readLine(line); s != Status::Ready) return s;
        const auto count = parseInt(line.substr(1));
        if (!count || *count > kMaxArgs) return fail("invalid multibulk length");
        if (!allowLarge_ && *count > 10) return fail("unauthenticated multibulk length");
        argsLeft_ = std::max<std::int64_t>(*count, 0);
    }
    while (argsLeft_ > 0) {
        if (bulkLength_ < 0) {
            if (cursor_ < input_.size() && input_.data()[cursor_] != '$') {
                return fail(std::string("expected '$', got '") + input_.data()[cursor_] + "'");
            }
            if (const Status s = readLine(line); s != Status::Ready) return s;
            const auto length = parseInt(line.substr(1));
            if (!length || *length < 0 || *length > kMaxBulk) return fail("invalid bulk length");
            if (!allowLarge_ && *length > 16 * 1024) return fail("unauthenticated bulk length");
            bulkLength_ = *length;
        }
        const auto length = static_cast<std::size_t>(bulkLength_);
        if (input_.size() - cursor_ < length + 2) return Status::NeedMore;
        if (input_.view().substr(cursor_ + length, 2) != "\r\n") return fail("expected CRLF after bulk");
        slices_.push_back({cursor_, length});
        cursor_ += length + 2;
        bulkLength_ = -1;
        --argsLeft_;
    }
    return Status::Ready;
}

RespParser::Status RespParser::parseInline() {
    const std::string_view text = input_.view();
    const std::size_t end = text.find('\n');
    if (end == std::string_view::npos) {
        return text.size() > kMaxLine ? fail("too big inline request") : Status::NeedMore;
    }
    constexpr std::string_view kSpace = " \t\r";
    const std::string_view line = text.substr(0, end);
    for (std::size_t i = line.find_first_not_of(kSpace); i != std::string_view::npos;) {
        const std::size_t stop = std::min(line.find_first_of(kSpace, i), line.size());
        slices_.push_back({i, stop - i});
        i = line.find_first_not_of(kSpace, stop);
    }
    // Any web page can make a browser POST to a port on this machine, with
    // commands hidden in the body. The request line comes first, so none of
    // them run if it ends the use of this protocol.
    if (slices_.size() == 3 && text.substr(slices_[2].offset).starts_with("HTTP/")) {
        slices_.clear();
        return Status::Http;
    }
    cursor_ = end + 1;
    return Status::Ready;
}

void ReplyWriter::header(char type, std::int64_t value) {
    char* p = out_.prepare(24);
    char* const start = p;
    *p++ = type;
    p = std::to_chars(p, p + 20, value).ptr;
    *p++ = '\r';
    *p++ = '\n';
    out_.commit(static_cast<std::size_t>(p - start));
}

void ReplyWriter::simple(std::string_view text) {
    out_.append("+");
    out_.append(text);
    out_.append("\r\n");
}

void ReplyWriter::error(std::string_view text) {
    // An error is a single line; echoed user input must not be able to end it.
    std::string safe(text);
    for (char& c : safe) {
        if (c == '\r' || c == '\n') c = ' ';
    }
    out_.append("-");
    out_.append(safe);
    out_.append("\r\n");
}

void ReplyWriter::bulk(std::string_view bytes) {
    header('$', static_cast<std::int64_t>(bytes.size()));
    out_.append(bytes);
    out_.append("\r\n");
}

void ReplyWriter::number(double value) {
    const std::string text = formatDouble(value);
    if (!resp3_) return bulk(text);
    out_.append(",");
    out_.append(text);
    out_.append("\r\n");
}

void ReplyWriter::null() { out_.append(resp3_ ? "_\r\n" : "$-1\r\n"); }
void ReplyWriter::nullArray() { out_.append(resp3_ ? "_\r\n" : "*-1\r\n"); }

void ReplyWriter::text(std::string_view text) {
    if (!resp3_) return bulk(text);
    header('=', static_cast<std::int64_t>(text.size() + 4));
    out_.append("txt:");
    out_.append(text);
    out_.append("\r\n");
}

void encodeCommand(Buffer& out, Args args) {
    ReplyWriter writer(out, false);
    writer.array(args.size());
    for (const std::string_view arg : args) writer.bulk(arg);
}

}  // namespace mr
