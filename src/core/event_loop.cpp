#include "core/event_loop.hpp"

#include <sys/eventfd.h>
#include <sys/timerfd.h>

#include <algorithm>
#include <cerrno>
#include <utility>

#include "util/sys.hpp"

namespace nexus {

EventLoop::EventLoop()
    : epoll_(check(::epoll_create1(EPOLL_CLOEXEC), "epoll_create1")),
      timer_(check(::timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC | TFD_NONBLOCK), "timerfd_create")),
      wakeup_(check(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK), "eventfd")) {
  watch(timer_.get(), EPOLLIN, [this](uint32_t) { run_timers(); });
  watch(wakeup_.get(), EPOLLIN, [this](uint32_t) { run_posted(); });
}

void EventLoop::watch(int fd, uint32_t events, IoHandler handler) {
  // One epoll_wait() can return several events. If the first handler closes fd 7 and
  // a new connection immediately reuses the number 7, the remaining event for the old
  // fd 7 must not reach the new one. The generation number tells them apart.
  uint32_t generation = next_generation_++;
  epoll_event event{};
  event.events = events;
  event.data.u64 = static_cast<uint64_t>(generation) << 32 | static_cast<uint32_t>(fd);
  check(::epoll_ctl(epoll_.get(), EPOLL_CTL_ADD, fd, &event), "epoll_ctl(ADD)");
  watches_[fd] = {generation, std::make_shared<IoHandler>(std::move(handler))};
}

void EventLoop::change(int fd, uint32_t events) {
  auto it = watches_.find(fd);
  if (it == watches_.end()) return;
  epoll_event event{};
  event.events = events;
  event.data.u64 = static_cast<uint64_t>(it->second.generation) << 32 | static_cast<uint32_t>(fd);
  check(::epoll_ctl(epoll_.get(), EPOLL_CTL_MOD, fd, &event), "epoll_ctl(MOD)");
}

void EventLoop::unwatch(int fd) {
  if (watches_.erase(fd)) ::epoll_ctl(epoll_.get(), EPOLL_CTL_DEL, fd, nullptr);
}

EventLoop::TimerId EventLoop::after(Clock::duration delay, std::function<void()> callback) {
  TimerId id{Clock::now() + delay, next_timer_++};
  timers_.emplace(id, std::move(callback));
  if (timers_.begin()->first == id) arm_timer();
  return id;
}

void EventLoop::cancel(TimerId id) {
  if (timers_.erase(id)) arm_timer();
}

// A single timerfd is kept armed for whichever deadline comes first.
void EventLoop::arm_timer() {
  itimerspec spec{};
  if (!timers_.empty()) {
    auto left = std::chrono::duration_cast<std::chrono::nanoseconds>(timers_.begin()->first.first - Clock::now());
    int64_t ns = std::max<int64_t>(left.count(), 1);  // zero would disarm the timer
    spec.it_value.tv_sec = ns / 1'000'000'000;
    spec.it_value.tv_nsec = ns % 1'000'000'000;
  }
  check(::timerfd_settime(timer_.get(), 0, &spec, nullptr), "timerfd_settime");
}

void EventLoop::run_timers() {
  uint64_t expirations = 0;
  [[maybe_unused]] ssize_t n = ::read(timer_.get(), &expirations, sizeof expirations);
  auto now = Clock::now();
  while (!timers_.empty() && timers_.begin()->first.first <= now) {
    auto callback = std::move(timers_.begin()->second);
    timers_.erase(timers_.begin());  // erase first: the callback may add or cancel timers
    callback();
  }
  arm_timer();
}

void EventLoop::post(std::function<void()> work) {
  {
    std::lock_guard lock(posted_mutex_);
    posted_.push_back(std::move(work));
  }
  uint64_t one = 1;
  [[maybe_unused]] ssize_t n = ::write(wakeup_.get(), &one, sizeof one);
}

void EventLoop::run_posted() {
  uint64_t count = 0;
  [[maybe_unused]] ssize_t n = ::read(wakeup_.get(), &count, sizeof count);
  std::vector<std::function<void()>> work;
  {
    std::lock_guard lock(posted_mutex_);
    work.swap(posted_);  // run the callbacks without holding the lock
  }
  for (auto& item : work) item();
}

void EventLoop::run() {
  running_ = true;
  epoll_event events[64];
  while (running_) {
    int count = ::epoll_wait(epoll_.get(), events, 64, -1);
    if (count < 0) {
      if (errno == EINTR) continue;
      throw_errno("epoll_wait");
    }
    for (int i = 0; i < count; ++i) {
      int fd = static_cast<int>(events[i].data.u64 & 0xFFFFFFFF);
      auto generation = static_cast<uint32_t>(events[i].data.u64 >> 32);
      auto it = watches_.find(fd);
      if (it == watches_.end() || it->second.generation != generation) continue;
      auto handler = it->second.handler;  // keeps it alive if it unwatches itself
      (*handler)(events[i].events);
    }
  }
}

void EventLoop::stop() { running_ = false; }

}  // namespace nexus
