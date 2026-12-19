// Memory management: contiguous allocation and page replacement.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "util/json.hpp"

namespace nexus {

enum class Fit { First, Best, Worst, Next };
Fit parse_fit(const std::string& name);

struct Block {
  std::string owner;       // empty = free
  uint64_t start = 0;
  uint64_t size = 0;
  uint64_t requested = 0;  // less than `size` when the request was rounded up
  bool is_free() const { return owner.empty(); }
};

// A memory that is handed out in contiguous blocks. The list of blocks always covers
// the whole memory, and two free blocks are never neighbours.
class Arena {
 public:
  Arena(uint64_t size, uint64_t unit, Fit fit);

  bool allocate(const std::string& owner, uint64_t size);  // false if no hole is big enough
  bool release(const std::string& owner);                  // false if it owns nothing
  void compact();                                          // slides everything together

  const std::vector<Block>& blocks() const { return blocks_; }
  uint64_t free_total() const;
  uint64_t largest_hole() const;
  uint64_t internal_fragmentation() const;  // wasted inside blocks, by rounding up
  // Share of free memory that is unusable for a request as big as all of it together.
  double external_fragmentation() const;

 private:
  size_t choose(uint64_t size) const;  // index of a hole, or blocks_.size()

  uint64_t unit_;
  Fit fit_;
  std::vector<Block> blocks_;
  uint64_t next_start_ = 0;  // Next Fit: where the previous search ended
};

// Runs {"size","unit","fit","steps":[{"op":"alloc|free|compact","name","size"}]} and
// reports the layout after every step.
Json run_arena(const Json& request);

enum class Replacement { Fifo, Lru, Optimal };
Replacement parse_replacement(const std::string& name);

struct PageStep {
  int page;
  std::vector<int> frames;  // -1 = empty
  bool fault;
  int evicted;              // -1 = none
  int frame;                // the frame that now holds `page`
};

std::vector<PageStep> replace_pages(const std::vector<int>& references, int frames, Replacement algorithm);

// Runs {"references":[..],"frames":n}: all three algorithms, plus the number of faults
// for every frame count (which shows Belady's anomaly for FIFO).
Json run_paging(const Json& request);

// Splits a virtual address and looks it up: {"address","page_size","table":[frame or -1]}.
Json translate_address(const Json& request);

}  // namespace nexus
