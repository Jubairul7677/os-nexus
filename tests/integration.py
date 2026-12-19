#!/usr/bin/env python3
"""End-to-end tests: start a real nexusd, drive it like a user would, look at the result.

    tests/integration.py BUILD_DIR [-k NAME]

Runs as a normal user too. Tests that need root or cgroup controllers are skipped
where those are missing.
"""
import http.client
import json
import os
import resource
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import time
import unittest

BUILD = os.path.abspath(sys.argv.pop(1) if len(sys.argv) > 1 and not sys.argv[1].startswith("-") else "build")
DEMO = f"{BUILD}/nexus-demo"


def free_port():
    with socket.socket() as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Daemon:
    def __init__(self, services=None, env=None):
        self.dir = tempfile.mkdtemp(prefix="nexus-test-")
        os.chmod(self.dir, 0o755)
        os.makedirs(f"{self.dir}/services")
        for name, text in (services or {}).items():
            self.write(name, text)
        self.env = {**os.environ, "NEXUS_SOCKET": f"{self.dir}/run/nexus.sock", **(env or {})}
        for _ in range(5):
            self.port = free_port()
            self.launch()
            if "is used by another program" not in self.output():
                break  # otherwise someone took the port in the meantime

    def launch(self):
        """Also used to start again after a crash: it then finds what its predecessor left behind."""
        with open(f"{self.dir}/output", "w") as log:
            self.process = subprocess.Popen(
                [f"{BUILD}/nexusd", "-s", f"{self.dir}/services", "-l", f"{self.dir}/logs", "-p", str(self.port)],
                env=self.env, stdout=log, stderr=subprocess.STDOUT)
        self.wait_for(lambda: "Control:" in self.output() or self.process.poll() is not None, "start-up")

    def write(self, name, text):
        with open(f"{self.dir}/services/{name}.conf", "w") as f:
            f.write(text)

    def output(self):
        with open(f"{self.dir}/output") as f:
            return f.read()

    def cli(self, *args, ok=True):
        r = subprocess.run([f"{BUILD}/nexus", *map(str, args)], env=self.env, capture_output=True, text=True, timeout=60)
        if ok and r.returncode != 0:
            raise AssertionError(f"nexus {' '.join(map(str, args))} failed: {r.stderr}\n--- daemon output ---\n{self.output()}")
        return r.stdout if ok else r

    def status(self):
        return json.loads(self.cli("status", "--json"))

    def service(self, name):
        return next((s for s in self.status()["services"] if s["name"] == name), None)

    def state(self, name):
        s = self.service(name)
        return s and s["state"]

    def wait_for(self, condition, what, timeout=10):
        end = time.time() + timeout
        while time.time() < end:
            value = condition()
            if value:
                return value
            time.sleep(0.03)
        raise AssertionError(f"timed out waiting for {what}\n--- daemon output ---\n{self.output()}")

    def wait_state(self, name, *states, timeout=10):
        return self.wait_for(lambda: self.state(name) in states, f"{name} to be {'/'.join(states)}", timeout)

    def open_files(self):
        out = []
        for fd in os.listdir(f"/proc/{self.process.pid}/fd"):
            try:
                out.append(os.readlink(f"/proc/{self.process.pid}/fd/{fd}"))
            except FileNotFoundError:
                pass  # closed in the meantime
        return out

    def lines(self, name):
        return [l["text"] for l in json.loads(self.cli("logs", name, "--json"))["lines"]]

    def http(self, method, path, body=None, token="right", host=None):
        c = http.client.HTTPConnection("127.0.0.1", self.port, timeout=30)
        headers = {"Host": host or f"localhost:{self.port}"}
        if token:
            headers["X-Nexus-Token"] = self.token() if token == "right" else token
        c.request(method, path, json.dumps(body) if body is not None else None, headers)
        r = c.getresponse()
        answer = r.status, r.read().decode()
        c.close()
        return answer

    def api(self, cmd, **request):
        status, text = self.http("POST", "/api", {"cmd": cmd, **request})
        assert status == 200, (status, text)
        return json.loads(text)

    def token(self):
        return self.cli("dashboard").strip().split("#")[1]

    def stop(self):
        if not os.path.exists(self.dir):
            return  # stopped before
        if self.process.poll() is None:
            self.process.terminate()
            try:
                self.process.wait(15)
            except subprocess.TimeoutExpired:
                self.process.kill()
                self.process.wait()
        report = [line for line in self.output().splitlines() if "Sanitizer" in line or "runtime error:" in line]
        shutil.rmtree(self.dir, ignore_errors=True)
        assert not report, report  # only possible in a build with -DNEXUS_SANITIZE


def process_state(pid):
    try:
        with open(f"/proc/{pid}/stat") as f:
            return f.read().rsplit(")", 1)[1].split()[0]
    except (FileNotFoundError, ProcessLookupError):
        return None


def alive(pid):
    return process_state(pid) not in (None, "Z")


def cgroups_are_usable(d):
    return "no permission to create cgroups" not in d.output() and "no cgroup v2" not in d.output()


class Base(unittest.TestCase):
    def daemon(self, services=None, **kw):
        d = Daemon(services, **kw)
        self.addCleanup(d.stop)
        return d

    def check_clean(self, d):
        """The daemon must not have noticed a bug in its own state machine."""
        self.assertNotIn("bug:", d.output())


class Supervision(Base):
    def test_restarts_with_growing_delay_then_gives_up(self):
        d = self.daemon({"flaky": f"command = {DEMO} crash 20 3\n[restart]\npolicy = on-failure\ndelay = 50ms\nlimit = 3\n"})
        d.wait_state("flaky", "failed")
        out = d.output()
        for delay in (50, 100, 200):
            self.assertIn(f"exited with code 3; restarting in {delay} ms", out)
        self.assertIn("4 times within 1m, giving up", out)
        self.assertEqual(d.service("flaky")["restarts"], 3)
        d.cli("start", "flaky")  # a manual start gets a fresh set of attempts
        d.wait_for(lambda: d.service("flaky")["restarts"] > 3, "another round")
        self.check_clean(d)

    def test_exit_reasons(self):
        d = self.daemon()
        d.cli("run", "segv", "--", DEMO, "segfault", ok=False)  # on a slow machine, 'run' already sees the crash
        d.wait_state("segv", "failed")
        self.assertEqual(d.service("segv")["last_exit"], "killed by SIGSEGV")
        d.cli("run", "fine", "--", "true")
        d.wait_state("fine", "finished")
        r = d.cli("run", "typo", "--", "no-such-program", ok=False)
        self.assertIn("could not run the command: No such file or directory", r.stderr)
        self.assertEqual(d.state("typo"), "failed")
        self.check_clean(d)

    def test_dependencies_start_in_order_and_stop_in_reverse(self):
        d = self.daemon({
            "web": f"command = {DEMO} steady\nneeds = db\n",
            "db": f"command = {DEMO} ready 400\nready = fd\n",
            "app": f"command = {DEMO} steady\nneeds = web\n"})
        d.wait_state("app", "running")
        out = d.output()  # in the log the order can be checked however slow the machine is
        order = [out.index(text) for text in ("web: waiting for 'db'", "db: running", "web: starting", "web: running", "app: starting")]
        self.assertEqual(order, sorted(order))
        d.cli("stop", "db")
        d.wait_state("db", "stopped")
        out = d.output()
        order = [out.index(f"{name}: stopped") for name in ("app", "web", "db")]
        self.assertEqual(order, sorted(order))
        d.cli("start", "app")  # brings back what it needs
        d.wait_state("app", "running")
        self.assertEqual(d.state("db"), "running")
        self.check_clean(d)

    def test_reason_of_an_early_failure_is_shown(self):
        d = self.daemon()
        self.assertIn("could not start: unknown user 'ghost'", d.cli("run", "x", "--user", "ghost", "--", "id", ok=False).stderr)

    def test_a_service_that_others_refer_to_cannot_be_removed(self):
        d = self.daemon()
        d.cli("run", "first", "--", "true")
        d.wait_state("first", "finished")
        d.write("second", f"command = {DEMO} steady\nafter = first\n")
        d.cli("reload")
        self.assertIn("refer to it", d.cli("remove", "first", ok=False).stderr)
        d.wait_state("second", "running")
        self.check_clean(d)

    def test_running_out_of_file_descriptors(self):
        d = self.daemon()

        def open_files():
            return sum(not name.endswith((".log", ".csv")) for name in d.open_files())
        used = open_files()
        resource.prlimit(d.process.pid, resource.RLIMIT_NOFILE, (used + 14, used + 14))
        for i in range(8):
            d.cli("run", f"s{i}", "--", DEMO, "steady", ok=False)
        self.assertIn("Too many open files", d.output())
        for i in range(8):
            d.cli("stop", f"s{i}", ok=False)
        d.wait_for(lambda: not any(s["pid"] > 0 for s in d.status()["services"]), "all to stop")
        d.cli("run", "later", "--", "true")  # it has recovered
        d.wait_state("later", "finished")
        d.wait_for(lambda: open_files() <= used, "every descriptor to be closed again")
        self.check_clean(d)

    def test_failed_dependency(self):
        d = self.daemon({"db": f"command = {DEMO} crash 10\nready = fd\n[restart]\npolicy = never\n",
                         "web": f"command = {DEMO} steady\nneeds = db\n"})
        d.wait_state("web", "failed")
        self.assertIn("web: cannot start: it needs 'db', which failed", d.output())

    def test_bad_configuration_is_explained(self):
        for services, message in [
            ({"a": "command = x\nneeds = b\n", "b": "command = x\nneeds = a\n"}, "dependency cycle: a -> b -> a"),
            ({"a": "command = x\n[limits]\nmemory = much\n"}, "a.conf:3: 'much' is not a valid size"),
        ]:
            d = self.daemon(services)
            d.process.wait(5)
            self.assertEqual(d.process.returncode, 1)
            self.assertIn(message, d.output())

    def test_stubborn_service_is_killed(self):
        d = self.daemon({"mule": f"command = {DEMO} stubborn\nstop_timeout = 300ms\n"})
        d.wait_for(lambda: d.lines("mule"), "first output")
        d.cli("stop", "mule")
        d.wait_state("mule", "stopped")
        self.assertIn("SIGTERM? No, thank you.", d.lines("mule"))
        self.assertIn("SIGKILL", d.service("mule")["last_exit"])

    def test_pause_really_stops_the_cpu(self):
        d = self.daemon()
        d.cli("run", "burn", "--", DEMO, "burn")
        pid = d.service("burn")["pid"]

        def ticks():
            with open(f"/proc/{pid}/stat") as f:
                fields = f.read().rsplit(")", 1)[1].split()
            return int(fields[11]) + int(fields[12])
        d.wait_for(lambda: ticks() > 5, "some CPU use")
        d.cli("pause", "burn")
        time.sleep(0.1)
        before = ticks()
        time.sleep(0.4)
        self.assertLessEqual(ticks() - before, 1)
        self.assertEqual(d.state("burn"), "paused")
        d.cli("resume", "burn")
        d.wait_for(lambda: ticks() > before + 5, "CPU use after resuming")
        d.cli("pause", "burn")
        d.cli("stop", "burn")  # stopping also has to work while paused
        d.wait_state("burn", "stopped", timeout=3)
        self.check_clean(d)

    def test_stop_reaches_every_descendant(self):
        d = self.daemon()
        d.cli("run", "fam", "--", DEMO, "family")
        d.wait_for(lambda: "the family is complete" in d.lines("fam"), "the family")
        tree = json.loads(d.cli("tree", "fam", "--json"))["processes"]
        self.assertEqual(len(tree), 5)  # including the one that detached itself
        pids = [p["pid"] for p in tree]
        d.cli("stop", "fam")
        d.wait_state("fam", "stopped")
        d.wait_for(lambda: not any(alive(p) for p in pids), "all of them to end", 3)

    def test_restart_changes_the_process(self):
        d = self.daemon({"s": f"command = {DEMO} steady\n"})
        d.wait_state("s", "running")
        old = d.service("s")["pid"]
        d.cli("restart", "s")
        d.wait_for(lambda: d.state("s") == "running" and d.service("s")["pid"] != old, "a new process")
        self.assertFalse(alive(old))
        self.check_clean(d)

    def test_attach(self):
        d = self.daemon()
        outsider = subprocess.Popen([DEMO, "steady"], stdout=subprocess.DEVNULL, cwd="/usr")
        d.cli("attach", "old", outsider.pid, "--restart")
        self.assertEqual(d.service("old")["pid"], outsider.pid)
        outsider.kill()
        outsider.wait()
        d.wait_for(lambda: d.state("old") == "running" and d.service("old")["pid"] not in (-1, outsider.pid), "a replacement")
        self.assertEqual(os.readlink(f"/proc/{d.service('old')['pid']}/cwd"), "/usr")
        self.assertIn("cannot be attached", d.cli("attach", "me", d.process.pid, ok=False).stderr)

    def test_reload(self):
        d = self.daemon({"a": f"command = {DEMO} steady\n", "b": f"command = {DEMO} steady\n"})
        d.wait_state("b", "running")
        d.write("c", f"command = {DEMO} steady\n")
        d.write("a", f"command = {DEMO} burn\n")
        os.unlink(f"{d.dir}/services/b.conf")
        d.cli("reload")
        d.wait_state("c", "running")
        d.wait_state("b", "stopped")
        self.assertTrue(d.service("a")["command"].endswith("steady"))
        d.cli("restart", "a")
        d.wait_for(lambda: d.service("a")["command"].endswith("burn"), "the new command")
        d.write("d", "command = \n")
        self.assertIn("'command' is missing", d.cli("reload", ok=False).stderr)
        self.assertEqual(d.state("c"), "running")  # a bad file changes nothing

    def test_shutdown_leaves_nothing_behind(self):
        d = self.daemon({"a": f"command = {DEMO} steady\n", "b": f"command = {DEMO} burn\nneeds = a\n"})
        d.wait_state("b", "running")
        pids = [d.service(n)["pid"] for n in "ab"]
        d.cli("shutdown")
        self.assertEqual(d.process.wait(10), 0)
        self.assertFalse(any(alive(p) for p in pids))

    def test_services_die_with_a_killed_daemon(self):
        d = self.daemon({"a": f"command = {DEMO} steady\n"})
        d.wait_state("a", "running")
        pid = d.service("a")["pid"]
        d.process.kill()
        d.process.wait()
        d.wait_for(lambda: not alive(pid), "the service to end", 3)
        d.launch()  # removes the empty cgroup that was left behind

    def test_two_daemons_leave_each_other_alone(self):
        first = self.daemon({"a": f"command = {DEMO} steady\n"})
        first.wait_state("a", "running")
        pid = first.service("a")["pid"]
        second = self.daemon({"a": f"command = {DEMO} steady\n"})  # its runtime directory is also called "run"
        second.wait_state("a", "running")
        self.assertEqual(first.state("a"), "running")
        self.assertEqual(first.service("a")["pid"], pid)
        second.stop()
        self.assertTrue(alive(pid))

    def test_services_of_a_killed_daemon_are_cleaned_up(self):
        d = self.daemon()
        d.cli("run", "fam", "--", DEMO, "family")
        d.wait_for(lambda: "the family is complete" in d.lines("fam"), "the family")
        pids = [p["pid"] for p in json.loads(d.cli("tree", "fam", "--json"))["processes"]]
        d.process.kill()
        d.process.wait()
        if not cgroups_are_usable(d):
            for pid in filter(alive, pids):
                os.kill(pid, signal.SIGKILL)
            self.skipTest("without cgroups, a detached process survives a killed daemon")
        self.assertTrue(any(alive(pid) for pid in pids))  # the detached one at least
        d.launch()
        d.wait_for(lambda: not any(alive(p) for p in pids), "the survivors to be killed", 3)

    def test_port_in_use(self):
        d = self.daemon()
        r = subprocess.run([f"{BUILD}/nexusd", "-p", str(d.port), "-r", f"{d.dir}/other", "-l", f"{d.dir}/logs"], env=d.env, capture_output=True, text=True, timeout=10)
        self.assertEqual(r.returncode, 1)
        self.assertIn(f"port {d.port} is used by another program. Choose another one, for example: --port {d.port + 1}", r.stderr)

    def test_only_one_daemon(self):
        d = self.daemon()
        r = subprocess.run([f"{BUILD}/nexusd", "-p", "0", "-l", f"{d.dir}/logs"], env=d.env, capture_output=True, text=True)
        self.assertEqual(r.returncode, 1)
        self.assertIn("already running", r.stderr)

    def test_log_files(self):
        d = self.daemon()
        d.cli("run", "talk", "--", "sh", "-c", "echo out; echo err >&2; printf 'no newline'")
        d.wait_state("talk", "finished")
        self.assertEqual(d.lines("talk"), ["out", "err", "no newline"])

        def written():
            with open(f"{d.dir}/logs/talk.log") as f:
                return f.read().count("\n") == 3
        d.wait_for(lambda: os.path.exists(f"{d.dir}/logs/talk.log") and written(), "the log file")
        self.assertTrue(os.path.exists(f"{d.dir}/logs/events.log"))
        with open(f"{d.dir}/logs/history.csv") as f:
            self.assertEqual(f.readline().strip(), "time,cpu_percent,memory_mb,processes")

    def test_log_files_do_not_stay_open(self):
        d = self.daemon()
        for i in range(25):
            d.cli("run", f"s{i}", "--", "echo", f"hello from {i}")
            d.wait_state(f"s{i}", "finished")
            d.cli("remove", f"s{i}")

        def all_written():
            for i in range(25):
                with open(f"{d.dir}/logs/s{i}.log") as f:
                    if f"hello from {i}" not in f.read():
                        return False
            return True
        d.wait_for(all_written, "all log files")
        self.assertLessEqual(sum(name.endswith(".log") for name in d.open_files()), 16)

    def test_background_mode(self):
        d = self.daemon()
        d.cli("shutdown")
        d.process.wait(10)
        r = subprocess.run([f"{BUILD}/nexusd", "-d", "-s", f"{d.dir}/services", "-p", "0", "-l", f"{d.dir}/logs"], env=d.env,
                           capture_output=True, text=True, timeout=10)
        self.assertEqual(r.returncode, 0, r.stderr)
        self.assertIn("running in the background", r.stdout)
        self.assertTrue(d.status()["ok"])
        d.cli("shutdown")


class Isolation(Base):
    def setUp(self):
        if BUILD.startswith("/tmp/"):
            self.skipTest("isolated services have a /tmp of their own and cannot see this build directory")

    def box(self, *extra):
        d = self.daemon()
        r = d.cli("run", "box", "--isolate", *extra, "--", DEMO, "who", ok=False)
        if "does not let ordinary users create namespaces" in r.stderr or "set up the private filesystem" in r.stderr:
            self.skipTest(r.stderr.strip())
        d.wait_state("box", "finished")
        return d, d.lines("box")

    def test_isolated_service_sees_only_itself(self):
        marker = tempfile.NamedTemporaryFile(dir="/tmp")
        d, lines = self.box()
        self.assertRegex(lines[0], r"^pid 2, uid \d+, host box$")
        self.assertLess(int(lines[2]), 10)                     # processes
        self.assertRegex(lines[3], r"CapEff:\s+0000000000000000")
        self.assertEqual(lines[4].strip(), "lo")               # network interfaces
        self.assertEqual(lines[5].strip(), "0")                # /tmp is empty
        self.assertNotEqual(socket.gethostname(), "box")
        self.assertTrue(os.path.exists(marker.name))
        marker.close()

    def test_system_call_filter(self):
        d = self.daemon()
        script = "import ctypes,os; l=ctypes.CDLL(None,use_errno=True); print(l.unshare(0x10000000), os.strerror(ctypes.get_errno()))"
        for name, extra in (("open", []), ("closed", ["--isolate"])):
            d.cli("run", name, *extra, "--", sys.executable, "-c", script, ok=False)
            d.wait_for(lambda: d.state(name) in ("finished", "failed"), name)
        if d.state("closed") == "failed":
            self.skipTest(d.service("closed")["last_exit"])
        self.assertEqual(d.lines("closed"), ["-1 Operation not permitted"])

    def test_hardened_service_cannot_become_root_in_a_new_namespace(self):
        d = self.daemon()
        script = ("import ctypes, os, platform, threading\n"
                  "libc = ctypes.CDLL(None, use_errno=True)\n"
                  "clone = {'x86_64': 56, 'aarch64': 220}[platform.machine()]\n"
                  "r = libc.syscall(clone, 0x10000000 | 17, 0, 0, 0, 0)\n"
                  "if r == 0: os._exit(0)\n"
                  "print(r, os.strerror(ctypes.get_errno()))\n"
                  "t = threading.Thread(target=print, args=('threads still work',)); t.start(); t.join()\n"
                  "print(os.popen('echo so do processes').read().strip())\n")
        d.cli("run", "box", "--isolate", "--", sys.executable, "-c", script, ok=False)
        d.wait_for(lambda: d.state("box") in ("finished", "failed"), "it to end")
        if "could not" in d.service("box")["last_exit"]:
            self.skipTest(d.service("box")["last_exit"])
        self.assertEqual(d.lines("box"), ["-1 Operation not permitted", "threads still work", "so do processes"])

    def test_stop_works_inside_a_pid_namespace(self):
        d = self.daemon()
        d.cli("run", "box", "--isolate", "--", "sleep", "1000", ok=False)
        if d.state("box") != "running":
            self.skipTest(d.service("box")["last_exit"])
        start = time.time()
        d.cli("stop", "box")
        d.wait_state("box", "stopped")
        self.assertLess(time.time() - start, 4.5)  # not killed after 5 s: our init forwards the SIGTERM
        self.assertIn("SIGTERM", d.service("box")["last_exit"])

    def test_exit_code_passes_through_init(self):
        d = self.daemon()
        d.cli("run", "box", "--isolate", "--", DEMO, "crash", "10", "7", ok=False)
        d.wait_state("box", "failed")
        if "could not" in d.service("box")["last_exit"]:
            self.skipTest(d.service("box")["last_exit"])
        self.assertEqual(d.service("box")["last_exit"], "exited with code 7")
        d.cli("run", "high", "--isolate", "--", "sh", "-c", "exit 200", ok=False)
        d.wait_state("high", "failed")
        self.assertEqual(d.service("high")["last_exit"], "exited with code 200")  # not a signal

    @unittest.skipUnless(os.geteuid() == 0, "needs root")
    def test_enter(self):
        d = self.daemon()
        d.cli("run", "box", "--isolate", "--", "sleep", "1000")
        d.env["ASAN_OPTIONS"] = "detect_leaks=0"  # the leak checker cannot work across pid namespaces
        self.assertEqual(d.cli("enter", "box", "hostname").strip(), "box")
        self.assertLess(int(d.cli("enter", "box", "--", "sh", "-c", "ls /proc | grep -c '^[0-9]'")), 10)
        # options after the service name belong to the command, not to nexus
        self.assertLess(len(d.cli("enter", "box", "ps", "-e", "-o", "pid=").split()), 10)
        self.assertEqual(d.cli("enter", "box", "sh", "-c", 'printf %s "$0"', "-n").strip(), "-n")

    @unittest.skipUnless(os.geteuid() == 0 and shutil.which("busybox"), "needs root and busybox")
    def test_own_root_directory(self):
        d = self.daemon()
        root = f"{d.dir}/image"
        script = os.path.join(os.path.dirname(os.path.abspath(__file__)), "../scripts/make-rootfs.sh")
        subprocess.run([script, root], check=True, capture_output=True)
        d.cli("run", "tiny", "--isolate", "--rootfs", root, "--", "/bin/sh", "-c", "ls /; echo $$; cat /etc/hostname 2>&1; echo x > /dev/null && echo null ok")
        d.wait_state("tiny", "finished")
        lines = d.lines("tiny")
        self.assertIn("bin", lines)
        self.assertNotIn("home", lines)
        self.assertIn("2", lines)
        self.assertIn("null ok", lines)

    @unittest.skipUnless(os.geteuid() == 0, "needs root")
    def test_sudo_user_becomes_the_default(self):
        d = self.daemon(env={"SUDO_USER": "nobody"})
        d.cli("run", "me", "--", "id", "-un")
        d.wait_state("me", "finished")
        self.assertEqual(d.lines("me"), ["nobody"])
        d.cli("run", "root", "--user", "root", "--", "id", "-un")
        d.wait_state("root", "finished")
        self.assertEqual(d.lines("root"), ["root"])


class Limits(Base):
    def limited(self, controller):
        d = self.daemon()
        note = d.status()["system"]["limits_note"]
        if note:
            self.skipTest(note)
        return d

    def test_memory(self):
        d = self.limited("memory")
        d.cli("run", "leak", "--memory", "40M", "--", DEMO, "leak", "100", ok=False)
        d.wait_state("leak", "failed")
        self.assertEqual(d.service("leak")["last_exit"], "killed by the kernel: went over its memory limit of 40.0 MB")

    def test_cpu(self):
        d = self.limited("cpu")
        d.cli("run", "burn", "--cpu", "25%", "--", DEMO, "burn")
        time.sleep(3)
        samples = []
        for _ in range(3):
            time.sleep(1)
            samples.append(d.service("burn")["cpu"])
        self.assertTrue(18 < sum(samples) / 3 < 32, samples)

    def test_fork_bomb(self):
        d = self.limited("pids")
        d.cli("run", "bomb", "--pids", "20", "--", DEMO, "forkbomb")
        d.wait_for(lambda: d.lines("bomb"), "the bomb to hit the limit")
        self.assertIn("fork refused after 19 processes", d.lines("bomb")[0])
        pids = [p["pid"] for p in json.loads(d.cli("tree", "bomb", "--json"))["processes"]]
        self.assertEqual(len(pids), 20)
        d.cli("stop", "bomb")
        d.wait_for(lambda: not any(alive(p) for p in pids), "the bomb to be gone", 3)


class Dashboard(Base):
    def test_access_control(self):
        d = self.daemon()
        self.assertEqual(d.http("POST", "/api", {"cmd": "status"}, token=None)[0], 401)
        self.assertEqual(d.http("POST", "/api", {"cmd": "status"}, token="0" * 32)[0], 401)
        self.assertEqual(d.http("POST", "/api", {"cmd": "status"}, host="evil.example")[0], 403)
        self.assertEqual(d.http("POST", "/api", {"cmd": "status"})[0], 200)
        for path in ("/../CMakeLists.txt", "/..%2fCMakeLists.txt", "/.git", "/nothing"):
            self.assertEqual(d.http("GET", path)[0], 404, path)
        for path in ("/token", "/dashboard.url"):
            mode = os.stat(f"{d.dir}/run{path}").st_mode & 0o777
            self.assertEqual(mode, 0o600, path)
        # Listening on this computer only.
        with open("/proc/net/tcp") as f:
            rows = [l.split() for l in f if f":{d.port:04X} " in l and " 0A " in l]
        self.assertTrue(rows and all(r[1].startswith("0100007F") for r in rows), rows)

    def test_garbage_does_not_hurt(self):
        d = self.daemon()
        for junk in (b"\x00\xff" * 500, b"GET\r\n\r\n", b"POST /api HTTP/1.1\r\nHost: x\r\nContent-Length: 99999999999\r\n\r\n", b"A" * 40000):
            with socket.create_connection(("127.0.0.1", d.port)) as s:
                s.sendall(junk)
        with socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET) as s:
            s.connect(d.env["NEXUS_SOCKET"])
            for junk in (b"{", b"[]", b'{"cmd":5}', b'{"cmd":"start"}', b'{"cmd":"kill","pid":1}', b"[" * 5000):
                s.send(junk)
                self.assertFalse(json.loads(s.recv(65536))["ok"], junk)
        self.assertTrue(d.status()["ok"])

    def test_many_idle_connections(self):
        d = self.daemon()
        idle = []
        for _ in range(150):
            s = socket.create_connection(("127.0.0.1", d.port))
            u = socket.socket(socket.AF_UNIX, socket.SOCK_SEQPACKET)
            d.wait_for(lambda: u.connect_ex(d.env["NEXUS_SOCKET"]) == 0, "a connection")
            idle += [s, u]
        self.assertTrue(d.status()["ok"])
        self.assertTrue(d.api("status")["ok"])
        self.assertLess(len(os.listdir(f"/proc/{d.process.pid}/fd")), 240)
        for s in idle:
            s.close()

    def test_live_stream(self):
        d = self.daemon({"s": f"command = {DEMO} steady\n"})
        c = http.client.HTTPConnection("127.0.0.1", d.port, timeout=10)
        self.addCleanup(c.close)
        c.request("GET", f"/api/stream?token={d.token()}&log=s", headers={"Host": f"localhost:{d.port}"})
        r = c.getresponse()
        seen = set()
        end = time.time() + 8
        d.cli("run", "x", "--", "true")
        while seen != {"live", "event", "output"} and time.time() < end:
            line = r.fp.readline().decode()
            if line.startswith("event: "):
                seen.add(line[7:].strip())
        self.assertEqual(seen, {"live", "event", "output"})

    def test_controlling_any_process(self):
        d = self.daemon()
        victim = subprocess.Popen(["sleep", "1000"])
        self.addCleanup(victim.kill)
        p = d.wait_for(lambda: next((p for p in d.api("ps")["processes"] if p["pid"] == victim.pid), None), "it to be listed")
        self.assertEqual(p["ppid"], os.getpid())
        who = {"pid": victim.pid, "start": p["start"]}
        self.assertTrue(d.api("suspend", **who)["ok"])
        d.wait_for(lambda: process_state(victim.pid) == "T", "it to be suspended")  # signals take a moment
        self.assertTrue(d.api("continue", **who)["ok"])
        self.assertTrue(d.api("renice", nice=7, **who)["ok"])
        self.assertEqual(os.getpriority(os.PRIO_PROCESS, victim.pid), 7)
        self.assertGreater(d.api("process", pid=victim.pid)["voluntary_switches"], 0)
        # The same number with another start time is a different process: hands off.
        self.assertIn("now belongs to another", d.api("kill", pid=victim.pid, start=p["start"] + 1)["error"])
        self.assertIsNone(victim.poll())
        self.assertTrue(d.api("terminate", **who)["ok"])
        self.assertEqual(victim.wait(5), -signal.SIGTERM)
        for pid in (1, 0, -1, d.process.pid):
            self.assertFalse(d.api("kill", pid=pid)["ok"])

    def test_modules(self):
        d = self.daemon()
        tasks = [{"name": "P1", "burst": 6}, {"name": "P2", "burst": 4}, {"name": "P3", "burst": 2}]
        self.assertAlmostEqual(d.api("schedule", policy="rr", quantum=2, tasks=tasks)["avg_waiting"], 16 / 3, 3)
        self.assertFalse(d.api("schedule", policy="nope", tasks=tasks)["ok"])
        steps = [{"op": "alloc", "name": "A", "size": 60}, {"op": "alloc", "name": "B", "size": 60}]
        self.assertEqual(d.api("arena", size=100, fit="best", steps=steps)["failures"], 1)
        self.assertEqual([r["faults"] for r in d.api("paging", references=[1, 2, 3, 4, 1, 2, 5, 1, 2, 3, 4, 5], frames=4)["results"]], [10, 8, 6])
        self.assertTrue(d.api("philosophers", strategy="naive")["deadlock"])
        self.assertFalse(d.api("philosophers", strategy="ordered")["deadlock"])

    def test_scheduling_real_processes(self):
        d = self.daemon()
        tasks = [{"name": "P1", "burst": 6}, {"name": "P2", "burst": 4}, {"name": "P3", "burst": 2}]
        for policy in ("fcfs", "sjf", "rr"):
            simulated = d.api("schedule", policy=policy, quantum=2, tasks=tasks)
            real = d.api("schedule_real", policy=policy, quantum=2, tasks=tasks, scale=40)
            self.assertTrue(real["ok"], real)
            first_runs = [t["name"] for t in sorted(real["tasks"], key=lambda t: t["start"])]
            self.assertEqual(first_runs, ["P3", "P2", "P1"] if policy == "sjf" else ["P1", "P2", "P3"])
            if real["interference"] < 10:  # the numbers only mean something on a quiet machine
                self.assertAlmostEqual(real["avg_turnaround"], simulated["avg_turnaround"], delta=simulated["avg_turnaround"] * 0.3)
        self.assertTrue(d.api("schedule_real", policy="linux", tasks=tasks, scale=20)["ok"])
        long = [{"name": "P1", "burst": 40}]
        self.assertIn("more than 30 seconds", d.api("schedule_real", policy="fcfs", tasks=long, scale=1000)["error"])

    def test_leak_advice_and_button(self):
        if not os.environ.get("NEXUS_SLOW_TESTS"):
            self.skipTest("takes 40 seconds, set NEXUS_SLOW_TESTS=1 to run it")
        d = self.daemon()
        d.cli("run", "leaky", "--", DEMO, "leak", "2")
        advice = d.wait_for(lambda: next((a for a in d.status()["advice"] if a["id"].startswith("leak-")), None), "the advice", 60)
        self.assertEqual(advice["action"], {"cmd": "restart", "name": "leaky"})
        old = d.service("leaky")["pid"]
        self.assertTrue(d.api(**advice["action"])["ok"])
        d.wait_for(lambda: d.service("leaky")["pid"] not in (-1, old), "a new process")


@unittest.skipUnless(os.geteuid() == 0, "needs root to try being someone else")
class Permissions(Base):
    def test_other_users_may_look_but_not_touch(self):
        d = self.daemon({"s": f"command = {DEMO} steady\n"})

        def as_nobody(*args):
            return subprocess.run([f"{BUILD}/nexus", *args], env=d.env, capture_output=True, text=True, user=65534, group=65534, extra_groups=[])
        try:
            looked = as_nobody("status")
        except PermissionError:
            self.skipTest("other users cannot reach this build directory, for example because the home directory is private")
        self.assertIn("running", looked.stdout)
        for command in (["stop", "s"], ["logs", "s"], ["logs", "s", "-f"], ["run", "x", "--", "id"], ["shutdown"]):
            self.assertIn("permission denied", as_nobody(*command).stderr, command)
        self.assertNotEqual(as_nobody("dashboard").returncode, 0)
        self.assertEqual(d.state("s"), "running")


if __name__ == "__main__":
    unittest.main(verbosity=2)
