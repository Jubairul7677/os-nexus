# Presenting OS Nexus

About ten minutes. Start with the project built and installed, and a terminal next to the browser.

## Before you begin

```sh
sudo nexusd -s examples/services -d
```

Open the address it prints. The service `worker` crashes on purpose, every few seconds and then ever less often, so there is something to see from the first moment.

## 1. It manages real processes (3 minutes)

1. **Overview.** Each row in the chart is a program, and its height is the CPU time it used. `sandbox` wants a whole CPU and gets a quarter.
2. **Services, `worker`.** It crashes, and the delay doubles: 1, 2, 4, 8, 16 seconds. Then OS Nexus gives up. *If you are late, press Start.*
3. **Dependencies.** Select `database` and press Stop. `website` stops first, because it needs the database. Then start `website`, and the database comes up before it.
4. **A memory limit.** In the terminal:
   ```sh
   sudo nexus run greedy --memory 50M -- nexus-demo leak 20
   sudo nexus events -f
   ```
   After about three seconds, the kernel kills it. Compare that with the sentence "went over its memory limit of 50.0 MB".
5. **A fork bomb that does no harm.**
   ```sh
   sudo nexus run bomb --pids 20 -- nexus-demo forkbomb
   sudo nexus logs bomb
   sudo nexus stop bomb
   ```

## 2. A container from scratch (1 minute)

```sh
sudo nexus run box --isolate -- sleep 1000
sudo nexus enter box
hostname        # box
ps ax           # only a handful. Process 1 is the small init of OS Nexus
ls /tmp         # empty
exit
```

## 3. Theory against practice (3 minutes)

1. **Scheduling.** The first example is the one from the proposal, with the same results. Point out how SJF has the lowest waiting time, and Round Robin the best response.
2. Choose **An editor next to a compiler** and press **Run with real processes**. The thin bars are real processes. They follow the simulation closely, and the numbers are a little higher, because reality has a price.
   *Stop `sandbox` first if the page says that other programs took too much of the CPU.*
3. **Memory, Page replacement, Belady's anomaly.** FIFO has more faults with 4 frames than with 3.

## 4. Deadlock (2 minutes)

1. **Synchronization, Race condition.** Without protection, a large part of the additions is lost. Run it twice: the result is never the same.
2. **Dining philosophers.** With "left fork, then right fork", five real threads block each other. OS Nexus finds the cycle in the resource graph and ends the dinner.
3. Choose "lower numbered fork first" and run it again. Nobody waits for ever, because a circle has become impossible.

## 5. To finish (1 minute)

**Optimizer.** If you start `sudo nexus run leaky -- nexus-demo leak 3` at the beginning of your talk, the warning about the leak is waiting here, with a button that restarts the program.

```sh
sudo nexus shutdown
```

## Questions you may be asked

**Why not systemd or Docker?** Those are far more complete. The point is to build the mechanism behind them and to be able to explain each part.

**Why a single-threaded event loop?** The daemon mostly waits. One thread that owns all the state needs no locks for it, so there can be no races in it. Work that blocks runs on other threads.

**What is a pidfd for?** A process number can be given to a new process as soon as the old one has ended. Between checking and sending a signal, it may already belong to someone else. A pidfd always refers to the same process.

**How can you reschedule processes without changing the kernel?** The kernel only schedules processes that can run. All of them except one are stopped with `SIGSTOP`, so it has no choice left. This is slower and less exact than a scheduler in the kernel, and the results show by how much.

**Why does MLFQ count time per level and not per turn?** Otherwise a program could give up the CPU just before its turn ends, and would stay in the top queue for ever.

**Is a cycle in the graph always a deadlock?** Only if every resource in it exists once. Try "A cycle, but no deadlock" on the Deadlocks page.

**Why is Optimal page replacement not used in practice?** It needs to know the future. It shows how good an algorithm could possibly be.

**Why does the process that is killed for memory not just get an error from `malloc`?** Linux hands out memory only when it is first written to. At that point there is no call left that could return an error.

**What would you do next?** Limits for disk access, a network connection for containers, and saving services that were started from the dashboard.
