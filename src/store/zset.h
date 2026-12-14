// ZSet: a sorted set. A skip list (with per-link spans, so rank queries are
// O(log n)) keeps members ordered by (score, member); a Dict gives O(1) score
// lookup by member.
#pragma once

#include <memory>
#include <string>
#include <string_view>

#include "dict.h"

namespace mnemo {

class ZSet {
 public:
  static constexpr std::size_t kMaxLevel = 32;

  struct Node {
    std::string member;
    double score = 0;
    Node* backward = nullptr;
    struct Level {
      Node* forward = nullptr;
      std::size_t span = 0;
    };
    std::unique_ptr<Level[]> level;
    std::size_t nlevel = 0;
  };

  enum class AddResult { Added, Updated, Unchanged };

  ZSet();
  ~ZSet();
  ZSet(const ZSet&) = delete;
  ZSet& operator=(const ZSet&) = delete;

  std::size_t size() const { return length_; }

  bool score_of(std::string_view member, double* out);
  AddResult add(std::string_view member, double score);
  bool remove(std::string_view member);
  // 0-based rank in ascending order, or -1 if the member is absent.
  i64 rank(std::string_view member);

  // 0-based position in ascending order; nullptr if out of range.
  Node* at(std::size_t index) const;
  Node* first() const { return header_->level[0].forward; }
  Node* last() const { return tail_; }
  // First node whose score is >= min (or > min when `exclusive`).
  Node* first_at_least(double min, bool exclusive) const;

 private:
  Node* insert_node(double score, std::string_view member);
  bool erase_node(double score, std::string_view member);
  static std::size_t random_level();

  Node* header_;
  Node* tail_ = nullptr;
  std::size_t length_ = 0;
  std::size_t level_ = 1;
  Dict<double> dict_;
};

}  // namespace mnemo
