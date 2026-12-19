// The classic synchronization problems, run with real threads on the real scheduler.
// Nothing here is simulated, so results differ a little from run to run.
//
// Every function blocks until its threads have finished. The daemon therefore calls
// them on a worker thread, never on the event loop.
#pragma once

#include "util/json.hpp"

namespace nexus {

// Several threads increment one counter: without protection, with a mutex, with a
// semaphore, and with an atomic instruction.
Json race_demo(const Json& request);

// Producer-Consumer on a bounded buffer, solved with two semaphores and a mutex.
Json producer_consumer_demo(const Json& request);

// Readers-Writers with a lock that favours either readers or writers.
Json readers_writers_demo(const Json& request);

// Dining Philosophers: "naive" really deadlocks, and the deadlock is found with the
// same cycle search as in algo/deadlock. "ordered" and "waiter" prevent it.
Json philosophers_demo(const Json& request);

}  // namespace nexus
