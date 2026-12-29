#include "ds/skip_list.hpp"

#include <new>

namespace mr {
namespace {

bool before(const SkipList::Node& node, double score, std::string_view member) {
    return node.score < score || (node.score == score && node.member < member);
}

}  // namespace

// The links live directly after the node in one allocation: most nodes have a
// single level, and following a link then costs one cache miss instead of two.
SkipList::Node* SkipList::createNode(int levels, double score, std::string_view member) {
    static_assert(sizeof(Node) % alignof(Link) == 0);
    const auto count = static_cast<std::size_t>(levels);
    void* memory = ::operator new(sizeof(Node) + count * sizeof(Link));
    Node* node = new (memory) Node{score, member, nullptr, levels};
    Link* links = reinterpret_cast<Link*>(node + 1);
    for (std::size_t i = 0; i < count; ++i) new (links + i) Link{nullptr, 0};
    return node;
}

void SkipList::destroyNode(Node* node) { ::operator delete(node); }

SkipList::SkipList() : head_(createNode(kMaxLevels, 0, {})), rng_(reinterpret_cast<std::uintptr_t>(this)) {}

SkipList::~SkipList() {
    for (Node* node = head_; node;) {
        Node* next = node->next();
        destroyNode(node);
        node = next;
    }
}

int SkipList::randomLevels() {
    int levels = 1;
    // Each level is kept with probability 1/4: 1.33 links per node on average.
    for (std::uint64_t bits = rng_.next(); levels < kMaxLevels && (bits & 3) == 0; bits >>= 2) ++levels;
    return levels;
}

void SkipList::insert(double score, std::string_view member) {
    Node* path[kMaxLevels];         // last node before the new one, per level
    std::size_t index[kMaxLevels];  // its position, counting the head as 0
    Node* node = head_;
    std::size_t position = 0;
    for (int level = levels_ - 1; level >= 0; --level) {
        for (Node* next; (next = node->link(level).next) && before(*next, score, member); node = next) {
            position += node->link(level).span;
        }
        path[level] = node;
        index[level] = position;
    }

    const int levels = randomLevels();
    for (; levels_ < levels; ++levels_) {
        path[levels_] = head_;
        index[levels_] = 0;
        head_->link(levels_) = {nullptr, size_};
    }

    Node* fresh = createNode(levels, score, member);
    for (int level = 0; level < levels; ++level) {
        Link& previous = path[level]->link(level);
        const std::size_t skipped = position - index[level];
        fresh->link(level) = {previous.next, previous.span - skipped};
        previous = {fresh, skipped + 1};
    }
    for (int level = levels; level < levels_; ++level) ++path[level]->link(level).span;

    fresh->prev = path[0] == head_ ? nullptr : path[0];
    if (fresh->next()) fresh->next()->prev = fresh;
    ++size_;
}

bool SkipList::erase(double score, std::string_view member) {
    Node* path[kMaxLevels];
    Node* node = head_;
    for (int level = levels_ - 1; level >= 0; --level) {
        for (Node* next; (next = node->link(level).next) && before(*next, score, member);) node = next;
        path[level] = node;
    }
    Node* target = path[0]->next();
    if (target == nullptr || target->score != score || target->member != member) return false;

    for (int level = 0; level < levels_; ++level) {
        Link& link = path[level]->link(level);
        if (link.next == target) {
            link = {target->link(level).next, link.span + target->link(level).span - 1};
        } else {
            --link.span;
        }
    }
    if (target->next()) target->next()->prev = target->prev;
    while (levels_ > 1 && head_->link(levels_ - 1).next == nullptr) --levels_;
    destroyNode(target);
    --size_;
    return true;
}

template <class Pred>
std::size_t SkipList::countWhile(Pred goesBefore) const {
    Node* node = head_;
    std::size_t count = 0;
    for (int level = levels_ - 1; level >= 0; --level) {
        for (Node* next; (next = node->link(level).next) && goesBefore(*next); node = next) {
            count += node->link(level).span;
        }
    }
    return count;
}

std::size_t SkipList::rank(double score, std::string_view member) const {
    return countWhile([&](const Node& node) { return before(node, score, member); });
}

std::size_t SkipList::countBelow(const ScoreRange& range) const {
    return countWhile([&](const Node& node) { return !range.aboveMin(node.score); });
}

std::size_t SkipList::countUpTo(const ScoreRange& range) const {
    return countWhile([&](const Node& node) { return range.belowMax(node.score); });
}

SkipList::Node* SkipList::at(std::size_t index) const {
    if (index >= size_) return nullptr;
    Node* node = head_;
    std::size_t remaining = index + 1;  // the head is position 0
    for (int level = levels_ - 1; level >= 0 && remaining > 0; --level) {
        while (node->link(level).next && node->link(level).span <= remaining) {
            remaining -= node->link(level).span;
            node = node->link(level).next;
        }
    }
    return node;
}

}  // namespace mr
