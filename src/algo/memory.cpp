#include "algo/memory.hpp"

#include <algorithm>
#include <stdexcept>

namespace nexus {

Fit parse_fit(const std::string& name) {
  if (name == "first") return Fit::First;
  if (name == "best") return Fit::Best;
  if (name == "worst") return Fit::Worst;
  if (name == "next") return Fit::Next;
  throw std::invalid_argument("unknown allocation strategy '" + name + "'");
}

Arena::Arena(uint64_t size, uint64_t unit, Fit fit) : unit_(std::max<uint64_t>(unit, 1)), fit_(fit) {
  blocks_.push_back({"", 0, size, 0});
}

size_t Arena::choose(uint64_t size) const {
  const size_t none = blocks_.size();
  size_t winner = none;
  if (fit_ == Fit::Next) {
    // Search from the previous position to the end, then from the beginning.
    for (int pass = 0; pass < 2; ++pass)
      for (size_t i = 0; i < blocks_.size(); ++i) {
        bool ahead = blocks_[i].start + blocks_[i].size > next_start_;
        if (ahead == (pass == 0) && blocks_[i].is_free() && blocks_[i].size >= size) return i;
      }
    return none;
  }
  for (size_t i = 0; i < blocks_.size(); ++i) {
    if (!blocks_[i].is_free() || blocks_[i].size < size) continue;
    if (fit_ == Fit::First) return i;
    if (winner == none || (fit_ == Fit::Best ? blocks_[i].size < blocks_[winner].size
                                             : blocks_[i].size > blocks_[winner].size))
      winner = i;
  }
  return winner;
}

bool Arena::allocate(const std::string& owner, uint64_t requested) {
  uint64_t size = (requested + unit_ - 1) / unit_ * unit_;
  size_t i = choose(size);
  if (i == blocks_.size()) return false;
  Block hole = blocks_[i];
  blocks_[i] = {owner, hole.start, size, requested};
  if (hole.size > size)
    blocks_.insert(blocks_.begin() + static_cast<std::ptrdiff_t>(i) + 1, {"", hole.start + size, hole.size - size, 0});
  next_start_ = hole.start + size;
  return true;
}

bool Arena::release(const std::string& owner) {
  bool found = false;
  for (auto& b : blocks_)
    if (!owner.empty() && b.owner == owner) {
      b.owner.clear();
      b.requested = 0;
      found = true;
    }
  // Coalescing: neighbouring holes become one, or memory would end up in splinters.
  for (size_t i = 0; i + 1 < blocks_.size();) {
    if (blocks_[i].is_free() && blocks_[i + 1].is_free()) {
      blocks_[i].size += blocks_[i + 1].size;
      blocks_.erase(blocks_.begin() + static_cast<std::ptrdiff_t>(i) + 1);
    } else {
      ++i;
    }
  }
  return found;
}

void Arena::compact() {
  uint64_t at = 0, free = free_total();
  std::erase_if(blocks_, [](const Block& b) { return b.is_free(); });
  for (auto& b : blocks_) {
    b.start = at;
    at += b.size;
  }
  if (free) blocks_.push_back({"", at, free, 0});
  next_start_ = at;
}

uint64_t Arena::free_total() const {
  uint64_t sum = 0;
  for (auto& b : blocks_) sum += b.is_free() ? b.size : 0;
  return sum;
}

uint64_t Arena::largest_hole() const {
  uint64_t largest = 0;
  for (auto& b : blocks_)
    if (b.is_free()) largest = std::max(largest, b.size);
  return largest;
}

uint64_t Arena::internal_fragmentation() const {
  uint64_t sum = 0;
  for (auto& b : blocks_) sum += b.is_free() ? 0 : b.size - b.requested;
  return sum;
}

double Arena::external_fragmentation() const {
  uint64_t free = free_total();
  return free ? 1.0 - static_cast<double>(largest_hole()) / static_cast<double>(free) : 0;
}

namespace {

uint64_t positive(const Json& value, const char* what, int64_t max) {
  int64_t n = value.integer(-1);
  if (n <= 0 || n > max) throw std::invalid_argument(std::string(what) + " must be from 1 to " + std::to_string(max));
  return static_cast<uint64_t>(n);
}

Json layout(const Arena& arena) {
  Json blocks = Json::array();
  for (auto& b : arena.blocks())
    blocks.push(Json::object({{"owner", b.owner}, {"start", b.start}, {"size", b.size}, {"requested", b.requested}}));
  return blocks;
}

}  // namespace

Json run_arena(const Json& r) {
  uint64_t size = positive(r["size"], "memory size", 1'000'000'000);
  uint64_t unit = positive(r["unit"].is_null() ? Json(1) : r["unit"], "allocation unit", static_cast<int64_t>(size));
  Arena arena(size, unit, parse_fit(r["fit"].str("first")));
  Json steps = Json::array();
  int failures = 0;
  if (r["steps"].items().size() > 200) throw std::invalid_argument("at most 200 steps");
  for (auto& step : r["steps"].items()) {
    std::string op = step["op"].str(), name = step["name"].str(), text;
    bool ok = true;
    if (op == "alloc") {
      uint64_t want = positive(step["size"], "request size", 1'000'000'000);
      if (name.empty()) throw std::invalid_argument("every request needs a process name");
      ok = arena.allocate(name, want);
      text = name + " asks for " + std::to_string(want);
      if (!ok) {
        ++failures;
        bool enough = arena.free_total() >= want;
        text += enough ? ": refused, " + std::to_string(arena.free_total()) + " is free but the largest hole is " +
                             std::to_string(arena.largest_hole())
                       : ": refused, only " + std::to_string(arena.free_total()) + " is free";
      }
    } else if (op == "free") {
      ok = arena.release(name);
      text = ok ? name + " ends" : name + " owns no memory";
    } else if (op == "compact") {
      arena.compact();
      text = "compaction";
    } else {
      throw std::invalid_argument("unknown step '" + op + "'");
    }
    steps.push(Json::object({{"text", text}, {"ok", ok}, {"blocks", layout(arena)}, {"free", arena.free_total()},
                             {"largest_hole", arena.largest_hole()}, {"internal", arena.internal_fragmentation()},
                             {"external", 100 * arena.external_fragmentation()}}));
  }
  return Json::object({{"steps", steps}, {"failures", failures}});
}

// -------------------------------------------------------------- page replacement

Replacement parse_replacement(const std::string& name) {
  if (name == "fifo") return Replacement::Fifo;
  if (name == "lru") return Replacement::Lru;
  if (name == "optimal") return Replacement::Optimal;
  throw std::invalid_argument("unknown page replacement algorithm '" + name + "'");
}

std::vector<PageStep> replace_pages(const std::vector<int>& refs, int frame_count, Replacement algorithm) {
  struct Frame {
    int page = -1;
    size_t loaded = 0;
    size_t used = 0;
  };
  std::vector<Frame> frames(static_cast<size_t>(frame_count));
  std::vector<PageStep> out;

  for (size_t now = 0; now < refs.size(); ++now) {
    // How soon is this frame's page used again? Only Optimal may look ahead, which is
    // why it cannot be built into a real system and serves as a yardstick instead.
    auto next_use = [&](const Frame& f) {
      return static_cast<size_t>(std::find(refs.begin() + static_cast<std::ptrdiff_t>(now) + 1, refs.end(), f.page) - refs.begin());
    };
    auto better_victim = [&](const Frame& a, const Frame& b) {
      if (a.page < 0 || b.page < 0) return a.page < 0 && b.page >= 0;  // empty frames first
      switch (algorithm) {
        case Replacement::Fifo: return a.loaded < b.loaded;
        case Replacement::Lru: return a.used < b.used;
        case Replacement::Optimal: {
          size_t next_a = next_use(a), next_b = next_use(b);
          return next_a != next_b ? next_a > next_b : a.loaded < b.loaded;
        }
      }
      return false;
    };
    PageStep step{refs[now], {}, false, -1, 0};
    auto hit = std::find_if(frames.begin(), frames.end(), [&](const Frame& f) { return f.page == refs[now]; });
    if (hit == frames.end()) {
      hit = std::min_element(frames.begin(), frames.end(), better_victim);
      step.fault = true;
      step.evicted = hit->page;
      *hit = {refs[now], now, now};
    }
    hit->used = now;
    step.frame = static_cast<int>(hit - frames.begin());
    for (auto& f : frames) step.frames.push_back(f.page);
    out.push_back(std::move(step));
  }
  return out;
}

Json run_paging(const Json& r) {
  std::vector<int> refs;
  for (auto& item : r["references"].items()) {
    int64_t page = item.integer(-1);
    if (page < 0 || page > 999) throw std::invalid_argument("page numbers must be from 0 to 999");
    refs.push_back(static_cast<int>(page));
  }
  if (refs.empty() || refs.size() > 100) throw std::invalid_argument("enter between 1 and 100 page numbers");
  int frames = static_cast<int>(positive(r["frames"], "number of frames", 10));

  auto faults = [](const std::vector<PageStep>& steps) {
    return std::count_if(steps.begin(), steps.end(), [](const PageStep& s) { return s.fault; });
  };
  Json results = Json::array();
  for (const char* name : {"fifo", "lru", "optimal"}) {
    Replacement algorithm = parse_replacement(name);
    auto steps = replace_pages(refs, frames, algorithm);
    Json list = Json::array(), by_frames = Json::array();
    for (auto& s : steps)
      list.push(Json::object({{"page", s.page}, {"fault", s.fault}, {"evicted", s.evicted}, {"frame", s.frame},
                              {"frames", Json(Json::Array(s.frames.begin(), s.frames.end()))}}));
    bool anomaly = false;
    long previous = 0;
    for (int n = 1; n <= 8; ++n) {
      long count = faults(replace_pages(refs, n, algorithm));
      if (n > 1 && count > previous) anomaly = true;  // more memory, yet more faults
      previous = count;
      by_frames.push(count);
    }
    results.push(Json::object({{"algorithm", name}, {"steps", list}, {"faults", faults(steps)},
                               {"fault_rate", 100.0 * static_cast<double>(faults(steps)) / static_cast<double>(refs.size())},
                               {"faults_by_frames", by_frames}, {"belady", anomaly}}));
  }
  return Json::object({{"results", results}});
}

Json translate_address(const Json& r) {
  uint64_t page_size = positive(r["page_size"], "page size", 1 << 30);
  if (page_size & (page_size - 1)) throw std::invalid_argument("the page size must be a power of two");
  int64_t address = r["address"].integer(-1);
  if (address < 0) throw std::invalid_argument("the address must be 0 or more");
  uint64_t page = static_cast<uint64_t>(address) / page_size, offset = static_cast<uint64_t>(address) % page_size;
  const auto& table = r["table"].items();
  Json out = Json::object({{"page", page}, {"offset", offset}});
  if (page >= table.size()) return out.set("result", "segfault").set("text", "outside the page table: segmentation fault");
  int64_t frame = table[page].integer(-1);
  if (frame < 0) return out.set("result", "fault").set("text", "page " + std::to_string(page) + " is not in memory: page fault");
  return out.set("result", "ok").set("frame", frame).set("physical", static_cast<uint64_t>(frame) * page_size + offset);
}

}  // namespace nexus
