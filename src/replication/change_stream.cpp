#include "replication/change_stream.hpp"

#include <random>

namespace mr {

std::string ChangeStream::randomId() {
    std::random_device random;
    std::string id;
    while (id.size() < 40) id += "0123456789abcdef"[random() % 16];
    return id;
}

void ChangeStream::append(std::string_view bytes, std::size_t keep) {
    offset_ += bytes.size();
    latest_.append(bytes);
    // Not on every call, so that the buffer rarely has to move its contents.
    if (latest_.size() > 2 * keep) latest_.consume(latest_.size() - keep);
}

bool ChangeStream::reachesBackTo(std::string_view id, std::uint64_t offset) const {
    const bool known = id == id_ || (id == previousId_ && offset <= previousEnd_);
    return known && offset <= offset_ && offset_ - offset <= latest_.size();
}

std::string_view ChangeStream::since(std::uint64_t offset) const {
    return latest_.view().substr(latest_.size() - (offset_ - offset));
}

void ChangeStream::adopt(std::string_view id, std::uint64_t offset) {
    id_ = id;
    offset_ = offset;
    previousId_.clear();
    previousEnd_ = 0;
    latest_.clear();
}

void ChangeStream::rename(std::string_view id) {
    if (id == id_) return;
    previousId_ = id_;
    previousEnd_ = offset_;
    id_ = id;
}

}  // namespace mr
