#include "core/log_writer.hpp"

#include <fcntl.h>
#include <sys/stat.h>

#include <cstdio>

namespace nexus {

LogWriter::LogWriter(std::string directory, uint64_t max_file_bytes)
    : directory_(std::move(directory)), max_file_bytes_(max_file_bytes), thread_([this] { run(); }) {}

LogWriter::~LogWriter() {
  queue_.close();
  thread_.join();
}

void LogWriter::write(std::string file, std::string text) {
  if (!queue_.try_push({std::move(file), std::move(text)})) dropped_.fetch_add(1, std::memory_order_relaxed);
}

void LogWriter::run() {
  while (auto line = queue_.pop()) {
    if (uint64_t lost = dropped_.exchange(0, std::memory_order_relaxed))
      append({line->file, "[log] " + std::to_string(lost) + " lines dropped: output came faster than the disk"});
    append(*line);
  }
}

void LogWriter::append(const Line& line) {
  std::string path = directory_ + "/" + line.file;
  // Services come and go, so files must not stay open for ever. Reopening is cheap.
  if (files_.size() >= kMaxOpenFiles && !files_.contains(line.file)) files_.clear();
  OpenFile& file = files_[line.file];
  if (file.fd && file.size > max_file_bytes_) {
    // Rotate: x.log becomes x.log.1, and the previous x.log.1 is replaced.
    file.fd.reset();
    ::rename(path.c_str(), (path + ".1").c_str());
  }
  if (!file.fd) {
    file.fd.reset(::open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0640));
    if (!file.fd) return;
    struct stat st {};
    file.size = ::fstat(file.fd.get(), &st) == 0 ? static_cast<uint64_t>(st.st_size) : 0;
  }
  std::string text = line.text + "\n";
  ssize_t n = ::write(file.fd.get(), text.data(), text.size());
  if (n > 0) file.size += static_cast<uint64_t>(n);
}

}  // namespace nexus
