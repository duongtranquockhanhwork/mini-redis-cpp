#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "util/random.hpp"

namespace mr {

// Skip list ordered by (score, member). Every link also stores how many nodes
// it jumps over; summing those along a search path gives a node's rank, so
// rank queries and access by index are O(log n) as well.
//
// Members are views: the owner (ZSet) keeps the bytes alive.
class SkipList {
public:
    struct Node;
    struct Link {
        Node* next;
        std::size_t span;  // distance to next in level-0 steps
    };
    struct Node {
        double score;
        std::string_view member;
        Node* prev;
        int levels;

        Link& link(int level) { return reinterpret_cast<Link*>(this + 1)[level]; }
        Node* next() { return link(0).next; }
    };

    SkipList();
    ~SkipList();
    SkipList(const SkipList&) = delete;
    SkipList& operator=(const SkipList&) = delete;

    static bool before(double scoreA, std::string_view memberA, double scoreB, std::string_view memberB) {
        return scoreA < scoreB || (scoreA == scoreB && memberA < memberB);
    }

    std::size_t size() const { return size_; }
    void insert(double score, std::string_view member);
    bool erase(double score, std::string_view member);

    // 0-based; nullptr when out of range.
    Node* at(std::size_t index) const;

    // How many nodes from the start satisfy pred(node), in O(log n). pred must
    // hold for some first nodes and fail for all the rest.
    template <class Pred>
    std::size_t countWhile(Pred pred) const {
        Node* node = head_;
        std::size_t count = 0;
        for (int level = levels_ - 1; level >= 0; --level) {
            for (Node* next; (next = node->link(level).next) && pred(*next); node = next) {
                count += node->link(level).span;
            }
        }
        return count;
    }

private:
    static constexpr int kMaxLevels = 32;

    static Node* createNode(int levels, double score, std::string_view member);
    static void destroyNode(Node* node);
    int randomLevels();

    Node* head_;  // sentinel with kMaxLevels links
    std::size_t size_ = 0;
    int levels_ = 1;
    Random rng_;
};

}  // namespace mr
