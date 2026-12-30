#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "util/buffer.hpp"

namespace mr {

// Everything that has changed the dataset, as one endless stream of commands.
// A position in it is a number of bytes. A server and its replicas share the
// stream, so (id, offset) names a state of the dataset on any of them.
//
// Only the latest part is kept. That is enough for a replica that was away for
// a moment to go on where it stopped, without copying everything again.
class ChangeStream {
public:
    ChangeStream() : id_(randomId()) {}

    const std::string& id() const { return id_; }
    const std::string& previousId() const { return previousId_; }
    std::uint64_t previousEnd() const { return previousEnd_; }
    std::uint64_t offset() const { return offset_; }
    std::size_t memory() const { return latest_.capacity(); }

    void append(std::string_view bytes, std::size_t keep);

    // Whether everything after that position is still here.
    bool reachesBackTo(std::string_view id, std::uint64_t offset) const;
    std::string_view since(std::uint64_t offset) const;

    // For a replica that has copied the dataset of its primary.
    void adopt(std::string_view id, std::uint64_t offset);
    // The dataset is not a state of any known stream.
    void forget() { adopt(randomId(), 0); }
    // From here on the stream has a new name, but up to this point it is the
    // same as before. That is what happens when a replica becomes a primary.
    void rename(std::string_view id);
    void branchOff() { rename(randomId()); }

private:
    static std::string randomId();

    std::string id_;
    std::string previousId_;
    std::uint64_t previousEnd_ = 0;
    std::uint64_t offset_ = 0;
    Buffer latest_;  // the bytes before offset_
};

}  // namespace mr
