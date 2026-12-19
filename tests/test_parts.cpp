// Parsing, configuration, the state machine, threads and HTTP.
#include <signal.h>

#include <atomic>
#include <thread>

#include "core/bounded_queue.hpp"
#include "core/event_loop.hpp"
#include "daemon/http_server.hpp"
#include "daemon/optimizer.hpp"
#include "daemon/service.hpp"
#include "proc/config.hpp"
#include "proc/depgraph.hpp"
#include "proc/procfs.hpp"
#include "sync/sync_lab.hpp"
#include "test.hpp"
#include "util/text.hpp"

using namespace nexus;

TEST(json_round_trip) {
  std::string text = R"({"a":[1,2.5,-3],"b":{"c":"line\nbreak \"quoted\" \u00e9"},"d":true,"e":null})";
  Json j = Json::parse(text);
  CHECK_EQ(j["a"].items()[1].num(), 2.5);
  CHECK_EQ(j["b"]["c"].str(), std::string("line\nbreak \"quoted\" \xc3\xa9"));
  CHECK_EQ(Json::parse(j.dump()).dump(), j.dump());
  CHECK_EQ(Json(9007199254740992.0 / 4).dump(), std::string("2251799813685248"));
  CHECK(j["missing"]["deeper"].is_null());
}

TEST(json_unicode_escapes) {
  CHECK_EQ(Json::parse(R"("\ud83d\ude00")").str(), std::string("\xf0\x9f\x98\x80"));  // an emoji: two escapes
  CHECK_EQ(Json::parse(R"("\ud83d!")").str(), std::string("\xef\xbf\xbd!"));           // half of one
  CHECK_EQ(Json::parse(R"("\u20ac")").str(), std::string("\xe2\x82\xac"));
}

TEST(json_rejects_garbage) {
  for (const char* bad : {"", "{", "[1,", "{\"a\"}", "\"open", "tru", "1 2", "{\"a\":1,}", "nan", "\"\\u12\""})
    CHECK_THROWS(Json::parse(bad), "bad JSON");
  CHECK_THROWS(Json::parse(std::string(100'000, '[')), "nested too deeply");
}

TEST(units) {
  CHECK_EQ(parse_size("64M"), uint64_t{64} << 20);
  CHECK_EQ(parse_size("1.5G"), uint64_t{3} << 29);
  CHECK_EQ(parse_size("4096"), uint64_t{4096});
  CHECK_THROWS(parse_size("12 parsecs"), "not a valid size");
  CHECK_THROWS(parse_size("-5M"), "not a valid size");
  CHECK_EQ(parse_duration("250ms").count(), 250);
  CHECK_EQ(parse_duration("1.5").count(), 1500);
  CHECK_THROWS(parse_duration("5 days"), "not a valid duration");
  CHECK_EQ(parse_cpu("50%"), 0.5);
  CHECK_EQ(parse_cpu("2"), 2.0);
  CHECK_EQ(parse_signal("SIGUSR1"), SIGUSR1);
  CHECK_EQ(format_duration(Millis(3'723'000)), std::string("1h02m"));
}

TEST(command_splitting) {
  auto words = split_command(R"(sh -c 'echo "hi there"' a\ b "" plain)");
  CHECK(words == (std::vector<std::string>{"sh", "-c", "echo \"hi there\"", "a b", "", "plain"}));
  CHECK_THROWS(split_command("echo 'oops"), "unclosed quote");
}

TEST(service_file) {
  ServiceConfig c = parse_service(
      "# a comment\ncommand = python3 -m http.server\nneeds = db cache\nready = fd\n"
      "[restart]\npolicy = always\ndelay = 1s\n[limits]\nmemory = 64M\ncpu = 50%\n[isolation]\nnamespaces = pid net\n",
      "web.conf", "web");
  CHECK_EQ(c.command.size(), size_t{3});
  CHECK(c.needs == (std::vector<std::string>{"db", "cache"}));
  CHECK(c.restart.policy == RestartPolicy::Always);
  CHECK_EQ(c.limits.cpu, 0.5);
  CHECK(c.isolation.mount);  // implied by pid, for the private /proc
  CHECK(!c.isolation.ipc);
}

TEST(service_file_errors_name_the_line) {
  CHECK_THROWS(parse_service("command = x\n[limits]\nmemroy = 1M\n", "a.conf", "a"), "a.conf:3: unknown setting 'limits.memroy'");
  CHECK_THROWS(parse_service("command = x\n[limits]\nmemory = lots\n", "a.conf", "a"), "a.conf:3: 'lots' is not a valid size");
  CHECK_THROWS(parse_service("directory = /\n", "a.conf", "a"), "'command' is missing");
  CHECK_THROWS(parse_service("command = x\n", "a.conf", "../etc"), "bad service name");
}

TEST(start_order_respects_dependencies) {
  auto order = start_order({{"web", {"db", "cache"}}, {"db", {}}, {"cache", {"db"}}});
  CHECK(order == (std::vector<std::string>{"db", "cache", "web"}));
  CHECK_THROWS(start_order({{"a", {"b"}}, {"b", {"c"}}, {"c", {"a"}}}), "dependency cycle: a -> b -> c -> a");
  CHECK_THROWS(start_order({{"a", {"ghost"}}}), "unknown service 'ghost'");
}

TEST(restart_delay_doubles_up_to_a_maximum) {
  RestartRules rules{.delay = Millis(100), .max_delay = Millis(1000)};
  CHECK_EQ(backoff_delay(rules, 1).count(), 100);
  CHECK_EQ(backoff_delay(rules, 2).count(), 200);
  CHECK_EQ(backoff_delay(rules, 4).count(), 800);
  CHECK_EQ(backoff_delay(rules, 5).count(), 1000);
  CHECK_EQ(backoff_delay(rules, 1000).count(), 1000);
}

TEST(state_machine) {
  CHECK(can_change(State::Starting, State::Running));
  CHECK(can_change(State::Backoff, State::Starting));
  CHECK(!can_change(State::Stopped, State::Paused));
  CHECK(!can_change(State::Stopping, State::Running));
  CHECK(!can_change(State::Failed, State::Running));
}

TEST(proc_stat_with_a_nasty_name) {
  auto p = parse_stat("42 (a) R (b) S 7 42 42 0 -1 4194304 100 0 5 0 30 20 0 0 20 5 3 0 12345 1000000 200 1 1");
  CHECK(p.has_value());
  CHECK_EQ(p->name, std::string("a) R (b"));
  CHECK_EQ(p->state, 'S');
  CHECK_EQ(p->ppid, 7);
  CHECK_EQ(p->cpu_ticks, uint64_t{50});
  CHECK_EQ(p->nice, 5);
  CHECK_EQ(p->threads, 3);
  CHECK_EQ(p->start_ticks, uint64_t{12345});
  CHECK(!parse_stat("garbage").has_value());
}

TEST(descendants_of_a_process) {
  std::vector<ProcInfo> all(5);
  int parents[] = {0, 1, 2, 1, 99};
  for (int i = 0; i < 5; ++i) all[static_cast<size_t>(i)].pid = i + 1, all[static_cast<size_t>(i)].ppid = parents[i];
  CHECK(descendants(all, 1) == (std::vector<pid_t>{2, 4, 3}));
}

TEST(bounded_queue_with_many_threads) {
  BoundedQueue<int> queue(8);
  std::atomic<long> sum{0};
  std::atomic<int> received{0};
  std::vector<std::thread> producers, consumers;
  for (int c = 0; c < 4; ++c)
    consumers.emplace_back([&] {
      while (auto item = queue.pop()) sum += *item, ++received;
    });
  for (int p = 0; p < 4; ++p)
    producers.emplace_back([&] {
      for (int i = 1; i <= 2000; ++i) queue.push(i);
    });
  for (auto& t : producers) t.join();
  queue.close();
  for (auto& t : consumers) t.join();
  CHECK_EQ(received.load(), 8000);
  CHECK_EQ(sum.load(), 4L * 2000 * 2001 / 2);
  CHECK(!queue.push(1));
}

TEST(bounded_queue_refuses_when_full) {
  BoundedQueue<int> queue(2);
  CHECK(queue.try_push(1) && queue.try_push(2));
  CHECK(!queue.try_push(3));
  queue.pop();
  CHECK(queue.try_push(3));
}

TEST(event_loop_timers_and_posts) {
  EventLoop loop;
  std::string order;
  loop.after(Millis(30), [&] { order += "c"; loop.stop(); });
  loop.after(Millis(10), [&] { order += "a"; });
  auto cancelled = loop.after(Millis(15), [&] { order += "X"; });
  std::thread other([&] {
    std::this_thread::sleep_for(Millis(20));
    loop.post([&] { order += "b"; });
  });
  loop.after(Millis(5), [&] { loop.cancel(cancelled); });
  loop.run();
  other.join();
  CHECK_EQ(order, std::string("abc"));
}

TEST(http_parsing) {
  HttpRequest r;
  std::string buffer = "POST /api?x=1&y=2 HTTP/1.1\r\nHost: localhost:7070\r\nContent-Length: 4\r\n\r\nbo";
  CHECK(parse_http(buffer, r) == ParseResult::Incomplete);
  buffer += "dyGET / HTTP/1.1\r\n\r\n";
  CHECK(parse_http(buffer, r) == ParseResult::Complete);
  CHECK_EQ(r.body, std::string("body"));
  CHECK_EQ(r.query["y"], std::string("2"));
  CHECK_EQ(r.headers["host"], std::string("localhost:7070"));
  CHECK(parse_http(buffer, r) == ParseResult::Complete);  // the second, pipelined request
  CHECK_EQ(r.path, std::string("/"));
  for (std::string bad : {"GET\r\n\r\n", "GET / FTP/1\r\n\r\n", "GET / HTTP/1.1\r\nContent-Length: -1\r\n\r\n",
                          "GET / HTTP/1.1\r\nContent-Length: 999999999\r\n\r\n", "GET / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"})
    CHECK(parse_http(bad, r) == ParseResult::Invalid);
}

namespace {
Snapshot one_process(double cpu, double memory_mb) {
  Snapshot s;
  s.system.memory_total = uint64_t{8} << 30;
  s.system.memory_available = uint64_t{4} << 30;
  ProcessSample p;
  p.pid = 1234;
  p.name = "app";
  p.start_ticks = 1;
  p.cpu = cpu;
  p.memory = static_cast<uint64_t>(memory_mb * 1048576);
  s.processes = {p};
  return s;
}
}  // namespace

TEST(optimizer_notices_a_leak) {
  Optimizer leaking, steady, loading;
  for (int i = 0; i < 40; ++i) {
    leaking.observe(one_process(1, 50 + i * 2), {});
    steady.observe(one_process(1, 50 + (i % 3)), {});
    loading.observe(one_process(1, i < 5 ? 50 : 300), {});  // one jump, then flat
  }
  CHECK(leaking.current().contains("leak-1234"));
  CHECK(steady.current().empty());
  CHECK(loading.current().empty());
}

TEST(optimizer_ignores_short_bursts) {
  Optimizer o;
  for (int i = 0; i < 10; ++i) o.observe(one_process(100, 50), {});
  CHECK(o.current().empty());
  for (int i = 0; i < 6; ++i) o.observe(one_process(100, 50), {});
  CHECK(o.current().contains("cpu-1234"));
  CHECK_EQ(o.current().at("cpu-1234").action["cmd"].str(), std::string("renice"));
  o.observe(one_process(3, 50), {});
  CHECK(o.current().empty());
}

TEST(synchronized_counters_lose_nothing) {
  Json r = race_demo(Json::parse(R"({"threads":4,"increments":50000})"));
  for (auto& result : r["results"].items()) {
    if (result["method"].str() == "none") CHECK(result["lost"].integer() > 0);
    else CHECK_EQ(result["lost"].integer(), 0);
  }
}

TEST(producer_consumer_delivers_everything_once) {
  Json r = producer_consumer_demo(Json::parse(R"({"producers":3,"consumers":2,"capacity":2,"items":40,"produce_ms":1,"consume_ms":1})"));
  CHECK(r["correct"].boolean());
  CHECK(r["peak"].integer() <= 2);
}

TEST(readers_and_writers_never_overlap) {
  for (const char* favour : {"readers", "writers"}) {
    Json r = readers_writers_demo(Json::object({{"favour", favour}, {"rounds", 3}}));
    CHECK_EQ(r["violations"].integer(), 0);
    CHECK(r["peak_readers"].integer() > 1);  // readers do share
  }
}

TEST(philosophers) {
  Json naive = philosophers_demo(Json::parse(R"({"strategy":"naive"})"));
  CHECK(naive["deadlock"].boolean());
  CHECK_EQ(naive["cycle"].items().size(), size_t{11});  // five philosophers, five forks, and back
  for (const char* strategy : {"ordered", "waiter"}) {
    Json r = philosophers_demo(Json::object({{"strategy", strategy}}));
    CHECK(!r["deadlock"].boolean());
    CHECK_EQ(r["meals"].integer(), r["expected_meals"].integer());
  }
}
