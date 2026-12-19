// The daemon's heart: one thread that sleeps in epoll_wait() until something happens.
//
// Everything the daemon reacts to is turned into a readable file descriptor: client
// sockets, child output pipes, process exits (pidfd), signals (signalfd) and timers
// (timerfd). The loop therefore uses no CPU while idle, unlike a polling thread.
//
// All state that belongs to the loop is touched only from the loop's thread, so it
// needs no locks. Other threads hand work over with post().
#pragma once

#include <sys/epoll.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

#include "util/fd.hpp"

namespace nexus {

class EventLoop {
 public:
  using Clock = std::chrono::steady_clock;
  using IoHandler = std::function<void(uint32_t events)>;
  using TimerId = std::pair<Clock::time_point, uint64_t>;

  EventLoop();
  EventLoop(const EventLoop&) = delete;
  EventLoop& operator=(const EventLoop&) = delete;

  // The loop never owns `fd`. Call unwatch() before closing it.
  void watch(int fd, uint32_t events, IoHandler handler);
  void change(int fd, uint32_t events);
  void unwatch(int fd);

  TimerId after(Clock::duration delay, std::function<void()> callback);
  void cancel(TimerId id);  // harmless if the timer already fired

  void post(std::function<void()> work);  // safe to call from any thread

  void run();   // returns after stop()
  void stop();  // loop thread only

 private:
  struct Watch {
    uint32_t generation;
    std::shared_ptr<IoHandler> handler;
  };

  void arm_timer();
  void run_timers();
  void run_posted();

  UniqueFd epoll_;
  UniqueFd timer_;
  UniqueFd wakeup_;  // eventfd that interrupts epoll_wait when post() is called
  std::unordered_map<int, Watch> watches_;
  std::map<TimerId, std::function<void()>> timers_;  // ordered by deadline
  uint32_t next_generation_ = 1;
  uint64_t next_timer_ = 1;
  bool running_ = false;

  std::mutex posted_mutex_;
  std::vector<std::function<void()>> posted_;  // guarded by posted_mutex_
};

}  // namespace nexus
