// Writes log files from a background thread, so that a slow disk can never stall the
// event loop. The loop produces lines, this thread consumes them.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <thread>

#include "core/bounded_queue.hpp"
#include "util/fd.hpp"

namespace nexus {

class LogWriter {
 public:
  explicit LogWriter(std::string directory, uint64_t max_file_bytes = 5 << 20);
  ~LogWriter();  // flushes everything that is still queued

  // Appends `text` plus a newline to <directory>/<file>. Never blocks: if the queue is
  // full the line is dropped, counted, and the loss is noted in the log itself.
  void write(std::string file, std::string text);

  const std::string& directory() const { return directory_; }

 private:
  struct Line {
    std::string file;
    std::string text;
  };
  struct OpenFile {
    UniqueFd fd;
    uint64_t size = 0;
  };

  static constexpr size_t kMaxOpenFiles = 16;

  void run();
  void append(const Line& line);

  std::string directory_;
  uint64_t max_file_bytes_;
  BoundedQueue<Line> queue_{8192};
  std::atomic<uint64_t> dropped_{0};
  std::map<std::string, OpenFile> files_;  // used only by the writer thread
  std::thread thread_;                     // last member, so it starts after the rest
};

}  // namespace nexus
