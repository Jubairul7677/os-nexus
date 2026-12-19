# How OS Nexus works

## The parts

```mermaid
flowchart LR
  browser["Dashboard (web/)"] -- "HTTP, server-sent events" --> api
  cli["nexus (src/cli)"] -- "Unix socket" --> api
  subgraph nexusd
    api["API"] --> supervisor["Supervisor"]
    api --> algo["Algorithms (src/algo)"]
    api --> lab["Sync lab thread"]
    api --> real["Real scheduling run"]
    sampler["Sampler thread"] -- snapshots --> optimizer["Optimizer"] --> api
    supervisor -- lines --> log["Log writer thread"]
  end
  supervisor -- "clone3, cgroups, signals" --> services["Services"]
  real -- "SIGSTOP, SIGCONT" --> workers["Worker processes"]
```

| Directory | Contents |
|---|---|
| `src/util` | File descriptors, system call helpers, text, JSON |
| `src/core` | Event loop, bounded queue, log writer |
| `src/proc` | Service files, dependency order, `/proc`, cgroups, creating and isolating processes |
| `src/algo` | Scheduling, memory and deadlock algorithms. No system calls, so easy to test |
| `src/sync` | The synchronization problems, with real threads |
| `src/daemon` | Supervisor, sampler, optimizer, real scheduling runs, API, servers, `main()` |
| `src/cli` | The `nexus` command |

## Four threads, and how they share data

| Thread | Job | Shares data through |
|---|---|---|
| Event loop | Everything that decides something | Nothing: its state belongs to it alone |
| Sampler | Reads `/proc` once a second | An immutable snapshot behind a mutex |
| Log writer | Writes files | A bounded queue (producer-consumer) |
| Sync lab | Runs the thread demos, which block | A bounded queue in, `EventLoop::post()` out |

The rule behind this: **whatever can block must not run on the event loop, and whatever the event loop owns is touched by no one else.** That leaves very few places where a lock is needed, and no place where two locks are held at once, so the daemon itself cannot deadlock.

The loop sleeps in `epoll_wait()`. Every kind of event arrives as a readable file descriptor: sockets, pipes, signals (`signalfd`), timers (`timerfd`), the end of an attached process (`pidfd`), and work from other threads (`eventfd`). Between events it uses no CPU time at all.

## Life of a service

```mermaid
stateDiagram-v2
  [*] --> Stopped
  Stopped --> Waiting: needs something first
  Waiting --> Starting
  Stopped --> Starting
  Starting --> Running: ready
  Running --> Paused
  Paused --> Running
  Running --> Backoff: crashed
  Backoff --> Starting: after a delay
  Backoff --> Failed: too many crashes
  Running --> Finished: ended by itself
  Running --> Stopping: stop
  Stopping --> Stopped
```

Every service has a *wanted* state and an *actual* state. Requests and process exits only change those facts. `Supervisor::reconcile()` then moves each service one step towards what is wanted, until nothing changes any more. The rule "start only when everything I need is ready" gives the start order, and "stop only when nobody needs me any more" gives the stop order.

If `nexusd` itself is killed, the kernel ends its services (`PR_SET_PDEATHSIG`). Whatever detached itself and survived is found in the cgroup and cleaned up at the next start.

After a crash, the delay doubles each time (backoff). After too many crashes within the window, the service counts as failed.

### What happens when a process is created (`src/proc/spawn.cpp`)

1. The daemon prepares everything, including the list of places where the program might be.
2. `clone3()` creates the child, with new namespaces if asked for, and returns a `pidfd`.
3. The child waits on a pipe. The daemon puts it into its cgroup and then lets it go. It therefore cannot run a single instruction outside its limits.
4. The child sets up its private file system, network, user and filter, and calls `execve()`.
5. If something fails, it writes the reason into a second pipe. That pipe is close-on-exec, so if the daemon reads end-of-file, `execve()` worked.

Between steps 2 and 4, the child may only make system calls. It is a copy of a program with several threads, but contains only one of them. If another thread held the `malloc` lock at that moment, nobody will ever release it in the copy, and the first allocation would hang.

## Which concept is where

| Concept | Where |
|---|---|
| Process creation, `clone`, `exec`, `wait`, zombies | `spawn.cpp`, the signal handler in `main.cpp` |
| Process states, process control block | `procfs.cpp`, Processes page |
| Signals | `main.cpp` (`signalfd`), `Supervisor::begin_stop` |
| Threads, mutex, condition variable | `bounded_queue.hpp`, `sampler.cpp` |
| Semaphores, barriers, readers-writers lock | `sync_lab.cpp` |
| Interprocess communication | Pipes (output, readiness, exec errors), Unix sockets, TCP |
| CPU scheduling | `scheduler.cpp` (policies), `schedule_sim.cpp`, `real_run.cpp` |
| Contiguous allocation, paging | `memory.cpp` |
| Deadlock avoidance and detection | `deadlock.cpp` |
| Resource limits | `cgroup.cpp` |
| Containers | `sandbox.cpp` |
| Protection | `SO_PEERCRED` in `socket_server.cpp`, capabilities and seccomp in `sandbox.cpp`, the token in `http_server.cpp` |
| Topological sort, cycle detection | `depgraph.cpp` |

## Scheduling: one policy, two worlds

Each policy answers a single question: which ready task has the lowest *rank*? FCFS and Round Robin give everyone the same rank, so the queue order decides. SJF and SRTF use the remaining time, Priority the priority, MLFQ the queue level, and Fair Share the weighted CPU time received so far. That is why most of them are only a few lines long.

`schedule_sim.cpp` runs a policy against a virtual clock. `real_run.cpp` runs *the same object* with real processes: it pins them to one CPU and looks every 2 ms whether the running one has used up its time, has gone to sleep, or has to make way. It then stops it with `SIGSTOP` and continues the next one with `SIGCONT`.

### When two things happen at the same moment

Textbooks differ here, so a solution from your course can differ without being wrong. The simulator does this:

- Processes that arrive, or whose I/O ends, join the queue before one that is interrupted at that moment.
- Between equals, whoever joined the queue first runs first. Those that arrive together join in the order of the table.
- A running process is only interrupted by one that is strictly better, not by an equal one.
- MLFQ: a turn that ends exactly at a reset has still ended.

The results were compared with a second, independent implementation on thousands of random workloads.

### Why the real result differs

The differences between the two results are the cost of reality:

- The dispatcher looks only every 2 ms, so a turn can be up to that much too long.
- Other programs also want the CPU. How much they took is measured, and reported if it was over 10%.
- A process that wakes up runs until the next look. Linux itself would decide at once, because it is told by an interrupt.

"Linux itself" is the same workload without interference. It switches far more often, because its time slices are a few milliseconds of *real* time, while the workload is stretched.

## Isolation: a container is made of these parts

| Mechanism | Effect |
|---|---|
| PID namespace | Sees only its own processes |
| Mount namespace, `pivot_root` | Own `/tmp` and `/proc`, or a completely different root directory |
| UTS, IPC, network namespace | Own hostname, shared memory, and a network with only loopback |
| User namespace | Root inside is an ordinary user outside |
| cgroup | Limits, and a reliable list of members |
| Empty capability set, `no_new_privs` | Even root has no special rights and can never get them |
| seccomp filter | The kernel refuses dangerous system calls, such as `mount`, `ptrace`, or creating a namespace to become root in |

A PID namespace needs a process number 1 that forwards signals and reaps orphans. That is `run_init()` in `sandbox.cpp`. Without it, `SIGTERM` would have no effect on most programs, because the kernel protects process 1 from signals that it does not handle.

## What was wrong in the original project

Found by reading the source of yell/process-manager:

| Original | Effect | Here |
|---|---|---|
| The watcher calls `WaitForMultipleObjects` with a timeout of 0, in a loop | Every watched process keeps a CPU core busy | `epoll_wait()` sleeps until something happens |
| It ignores the result of that call | It usually continues *without* holding the mutex, so the class is not thread-safe | State belongs to one thread |
| It restarts a crashed program immediately, for ever | A program that crashes at start-up is restarted without end | Backoff and a limit |
| `TerminateProcess` on the main process | Its children keep running | The whole cgroup is killed |
| Stopping means killing | The program cannot save its work | `SIGTERM` first, then `SIGKILL` after a timeout |
| "Still running" is recognized by exit code 259 | A program that exits with 259 looks alive | The kernel reports the exit |
| A handle keeps its value after it has been closed | It may refer to something else later | `UniqueFd`, `pidfd` |

## Limitations

- The real scheduling runs use processes that only compute or sleep. Scheduling arbitrary programs this way would need to handle many threads per program.
- Without cgroups, a process that has both detached itself *and* changed its environment cannot be traced back to its service.
- A network namespace gets only loopback. A connection to the outside would need a virtual network cable (`veth`) and address translation.
- The memory and deadlock modules are simulations. Linux does not let a program choose the kernel's page replacement.
- The leak detector looks at resident memory. A cache that grows steadily looks the same as a leak, which is why it says "may be".
- Everyone who can use `sudo` on this computer can read the dashboard key. It protects against other programs and web pages, not against the administrator.
