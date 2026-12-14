#include "zset.h"

namespace mnemo {

namespace {

// n sorts strictly before (score, member)
inline bool before(const ZSet::Node* n, double score, std::string_view member) {
  return n->score < score || (n->score == score && std::string_view(n->member) < member);
}
// n sorts before or equal to (score, member)
inline bool at_or_before(const ZSet::Node* n, double score, std::string_view member) {
  return n->score < score || (n->score == score && std::string_view(n->member) <= member);
}

}  // namespace

ZSet::ZSet() {
  header_ = new Node();
  header_->level = std::make_unique<Node::Level[]>(kMaxLevel);
  header_->nlevel = kMaxLevel;
}

ZSet::~ZSet() {
  Node* n = header_->level[0].forward;
  while (n) {
    Node* next = n->level[0].forward;
    delete n;
    n = next;
  }
  delete header_;
}

std::size_t ZSet::random_level() {
  std::size_t lvl = 1;
  while ((rand_u64() & 3) == 0 && lvl < kMaxLevel) ++lvl;  // p = 1/4
  return lvl;
}

ZSet::Node* ZSet::insert_node(double score, std::string_view member) {
  Node* update[kMaxLevel];
  std::size_t rank[kMaxLevel];
  Node* x = header_;
  for (std::size_t i = level_; i-- > 0;) {
    rank[i] = (i == level_ - 1) ? 0 : rank[i + 1];
    while (x->level[i].forward && before(x->level[i].forward, score, member)) {
      rank[i] += x->level[i].span;
      x = x->level[i].forward;
    }
    update[i] = x;
  }
  const std::size_t lvl = random_level();
  if (lvl > level_) {
    for (std::size_t i = level_; i < lvl; ++i) {
      rank[i] = 0;
      update[i] = header_;
      update[i]->level[i].span = length_;
    }
    level_ = lvl;
  }
  Node* n = new Node();
  n->member.assign(member);
  n->score = score;
  n->nlevel = lvl;
  n->level = std::make_unique<Node::Level[]>(static_cast<std::size_t>(lvl));
  for (std::size_t i = 0; i < lvl; ++i) {
    n->level[i].forward = update[i]->level[i].forward;
    update[i]->level[i].forward = n;
    n->level[i].span = update[i]->level[i].span - (rank[0] - rank[i]);
    update[i]->level[i].span = (rank[0] - rank[i]) + 1;
  }
  for (std::size_t i = lvl; i < level_; ++i) update[i]->level[i].span++;
  n->backward = (update[0] == header_) ? nullptr : update[0];
  if (n->level[0].forward)
    n->level[0].forward->backward = n;
  else
    tail_ = n;
  ++length_;
  return n;
}

bool ZSet::erase_node(double score, std::string_view member) {
  Node* update[kMaxLevel];
  Node* x = header_;
  for (std::size_t i = level_; i-- > 0;) {
    while (x->level[i].forward && before(x->level[i].forward, score, member))
      x = x->level[i].forward;
    update[i] = x;
  }
  x = x->level[0].forward;
  if (!x || x->score != score || x->member != member) return false;
  for (std::size_t i = 0; i < level_; ++i) {
    if (update[i]->level[i].forward == x) {
      update[i]->level[i].span += x->level[i].span - 1;
      update[i]->level[i].forward = x->level[i].forward;
    } else {
      update[i]->level[i].span -= 1;
    }
  }
  if (x->level[0].forward)
    x->level[0].forward->backward = x->backward;
  else
    tail_ = x->backward;
  while (level_ > 1 && header_->level[level_ - 1].forward == nullptr) --level_;
  --length_;
  delete x;
  return true;
}

bool ZSet::score_of(std::string_view member, double* out) {
  double* s = dict_.find(member);
  if (!s) return false;
  *out = *s;
  return true;
}

ZSet::AddResult ZSet::add(std::string_view member, double score) {
  if (double* cur = dict_.find(member)) {
    if (*cur == score) return AddResult::Unchanged;
    erase_node(*cur, member);
    insert_node(score, member);
    *cur = score;
    return AddResult::Updated;
  }
  insert_node(score, member);
  double s = score;
  dict_.try_emplace(member, std::move(s));
  return AddResult::Added;
}

bool ZSet::remove(std::string_view member) {
  double* cur = dict_.find(member);
  if (!cur) return false;
  const double sc = *cur;
  erase_node(sc, member);
  dict_.erase(member);
  return true;
}

i64 ZSet::rank(std::string_view member) {
  double* sc = dict_.find(member);
  if (!sc) return -1;
  const double score = *sc;
  std::size_t rank = 0;
  Node* x = header_;
  for (std::size_t i = level_; i-- > 0;) {
    while (x->level[i].forward && at_or_before(x->level[i].forward, score, member)) {
      rank += x->level[i].span;
      x = x->level[i].forward;
    }
    if (x != header_ && x->member == member) return static_cast<i64>(rank) - 1;
  }
  return -1;
}

ZSet::Node* ZSet::at(std::size_t index) const {
  if (index >= length_) return nullptr;
  const std::size_t want = index + 1;
  std::size_t traversed = 0;
  Node* x = header_;
  for (std::size_t i = level_; i-- > 0;) {
    while (x->level[i].forward && traversed + x->level[i].span <= want) {
      traversed += x->level[i].span;
      x = x->level[i].forward;
    }
    if (traversed == want) return x;
  }
  return nullptr;
}

ZSet::Node* ZSet::first_at_least(double min, bool exclusive) const {
  Node* x = header_;
  for (std::size_t i = level_; i-- > 0;) {
    while (x->level[i].forward &&
           (exclusive ? x->level[i].forward->score <= min : x->level[i].forward->score < min))
      x = x->level[i].forward;
  }
  return x->level[0].forward;
}

}  // namespace mnemo
