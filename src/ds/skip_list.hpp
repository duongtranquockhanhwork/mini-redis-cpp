#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

#include "util/random.hpp"

namespace mr {

struct ScoreRange {
    double min;
    double max;
    bool minExclusive = false;
    bool maxExclusive = false;

    bool aboveMin(double score) const { return minExclusive ? score > min : score >= min; }
    bool belowMax(double score) const { return maxExclusive ? score < max : score <= max; }
    bool contains(double score) const { return aboveMin(score) && belowMax(score); }
};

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

    std::size_t size() const { return size_; }
    void insert(double score, std::string_view member);
    bool erase(double score, std::string_view member);

    // Number of nodes that sort before (score, member).
    std::size_t rank(double score, std::string_view member) const;
    // 0-based; nullptr when out of range.
    Node* at(std::size_t index) const;

    // Number of nodes with a score below / not above the range's bounds. The
    // nodes inside the range have indexes [countBelow, countUpTo).
    std::size_t countBelow(const ScoreRange& range) const;
    std::size_t countUpTo(const ScoreRange& range) const;

private:
    static constexpr int kMaxLevels = 32;

    static Node* createNode(int levels, double score, std::string_view member);
    static void destroyNode(Node* node);
    int randomLevels();

    // Walks right while goesBefore(node) holds; returns how many nodes that is.
    template <class Pred>
    std::size_t countWhile(Pred goesBefore) const;

    Node* head_;  // sentinel with kMaxLevels links
    std::size_t size_ = 0;
    int levels_ = 1;
    Random rng_;
};

}  // namespace mr
