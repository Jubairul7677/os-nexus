# OS Nexus

A process and resource manager for Linux that also teaches the classic operating system algorithms. It supervises real programs, enforces real limits, and runs the textbook algorithms next to them, so that theory and practice can be compared. It was built as an Operating Systems course project.

**Demo video (3 min, with narration):** [docs/OS-Nexus-demo.mp4](docs/OS-Nexus-demo.mp4)
Drive Link For the video : https://drive.google.com/drive/folders/1cJe4zdANCD7JG7XhjrH9FW1sNgX51oMf?usp=drive_link

![Overview page](docs/screenshots/overview.png)

| Module | What it does | Real or simulated |
|---|---|---|
| Process manager | Starts, stops, pauses and restarts programs, recovers from crashes, respects dependencies, takes over running processes, shows the process tree | Real |
| CPU scheduling | FCFS, SJF, SRTF, Round Robin, Priority (with aging), MLFQ, fair share | Both, side by side |
| Memory | First, Best, Worst and Next Fit, fragmentation, FIFO, LRU and Optimal page replacement, address translation | Simulated |
| Deadlocks | Banker's algorithm, deadlock detection, resource allocation graph | Simulated |
| Synchronization | Race conditions, Producer-Consumer, Readers-Writers, Dining Philosophers | Real threads |
| Optimizer | Finds busy programs, memory leaks, crash loops and zombies, and suggests a fix | Real |
| Limits and isolation | CPU, memory and process limits, containers built from namespaces | Real |

It is written in C++20 without any libraries. The dashboard is plain HTML, CSS and JavaScript, and works offline.

## Screenshots

| | |
|---|---|
| ![Services page](docs/screenshots/services.png) | ![CPU scheduling page](docs/screenshots/scheduling.png) |
| **Services** restart after a crash, start in the right order and stay within their limits. | **CPU scheduling** compares seven policies, simulated and measured on real processes. |
| ![Deadlocks page](docs/screenshots/deadlocks.png) | ![Synchronization page](docs/screenshots/synchronization.png) |
| **Deadlocks** finds the cycle in a resource allocation graph and runs the Banker's algorithm. | **Synchronization** runs the classic problems with real threads, such as the dining philosophers. |

## Build and start

You need Linux with kernel 5.14 or newer, GCC 11 or newer (or a recent Clang) and CMake 3.20 or newer. Ubuntu 22.04 and later have all of that. On Windows, use Ubuntu inside WSL2.

```sh
sudo apt install build-essential cmake python3

cmake -B build
cmake --build build -j
sudo cmake --install build        # puts nexusd, nexus and nexus-demo in /usr/local/bin

sudo nexusd -s examples/services
```

`nexusd` prints the address of the dashboard. Open it in a browser, on Windows too. The long number at the end is a key: without it, no other program can control your processes through the dashboard. `sudo nexus dashboard` prints the address again.

If port 7070 is taken, choose another one with `--port 7071`.

Ctrl+C stops `nexusd` and every service, in the right order. With `-d` it runs in the background instead, and `sudo nexus shutdown` stops it.

To remove it again: `sudo xargs rm -f < build/install_manifest.txt`.

### Does it have to run as root?

No, but then the kernel does not allow limits, and you can only control your own processes. Everything else works, including isolation (on Ubuntu 23.10 and later, AppArmor may forbid that for ordinary users).

With `sudo`, only `nexusd` itself is root. Services run as you, unless their file says `user = root`.

### "No cpu/memory/pids controller available"

`nexusd` says this when the kernel does not offer it cgroup v2 limits. Everything else still works.

On Windows this means that WSL2 is still using the older cgroup v1. Current versions use v2 by themselves, so first run this in PowerShell, then open Ubuntu again:

```powershell
wsl --update
wsl --shutdown
```

If the message remains:

1. Look into `/etc/wsl.conf` in Ubuntu. If it contains `cgroups=v1`, delete that line.
2. Put this into `C:\Users\<you>\.wslconfig`:

   ```ini
   [wsl2]
   kernelCommandLine = cgroup_no_v1=all
   ```

Then run `wsl --shutdown` once more.

## Use it from the terminal

```sh
sudo nexus status                        # all services
sudo nexus run web --memory 64M --cpu 50% --restart on-failure -- python3 -m http.server 8000
sudo nexus run box --isolate -- sleep 1000
sudo nexus enter box                     # a shell inside the box
sudo nexus logs web -f                   # follow its output
sudo nexus tree web                      # every process it has started
sudo nexus attach editor 4711 --restart  # look after a process that is already running
sudo nexus events -f                     # what happens, as it happens

nexus schedule examples/workload.txt --quantum 4          # compare all policies
sudo nexus schedule examples/workload.txt --quantum 4 --real   # the same with real processes
```

`nexus help` lists everything. `status`, `tree`, `logs` and `events` also take `--json`.

## Service files

One file per service, named `<service>.conf`. See `examples/services` for complete ones.

```ini
command = python3 -m http.server 8088
directory = /usr/share
needs = database           # start after it, stop before it, fail if it fails
env = MODE=demo            # may be repeated
ready = start              # or fd: the service writes a line to file descriptor 3 when ready
stop_signal = TERM
stop_timeout = 5s          # then it is killed
nice = 5

[restart]
policy = on-failure        # never, on-failure or always
delay = 500ms              # doubles after each failure
max_delay = 30s
limit = 5                  # give up after 5 failures...
window = 1m                # ...within one minute

[limits]
memory = 64M
cpu = 50%                  # of one CPU; 200% means two CPUs
pids = 20
files = 1024

[isolation]
namespaces = pid mount uts ipc net    # or: all
hostname = web
rootfs = /srv/tiny         # its own root directory, see scripts/make-rootfs.sh
harden = yes               # no privileges, and a system call filter
```

Other keys: `user`, `autostart`, `after` (ordering only) and `ready_timeout`. After a change, run `sudo nexus reload`. An isolated service has its own empty `/tmp`, so it cannot start programs from there.

## Tests

```sh
cd build && ctest --output-on-failure        # or: sudo ctest, which also tests limits
```

The unit tests check the algorithms against textbook results. The integration tests start a real `nexusd` and use it as a person would. To search for memory errors or data races, build with `-DNEXUS_SANITIZE=address,undefined` or `-DNEXUS_SANITIZE=thread`.

## More

- [docs/DESIGN.md](docs/DESIGN.md) explains how it works, and which operating system concept is where.
- [docs/DEMO.md](docs/DEMO.md) is a script for presenting it, with likely questions and answers.
- [docs/OS-Nexus-demo.mp4](docs/OS-Nexus-demo.mp4) is a three-minute narrated video of it running.

## Credits

The idea comes from [yell/process-manager](https://github.com/yell/process-manager) (MIT), a Windows process manager in C++11. All code here is new. The dashboard uses the typeface [B612](https://github.com/polarsys/b612) (SIL Open Font License, see `web/b612-license.txt`).

## License

MIT, see [LICENSE](LICENSE).
