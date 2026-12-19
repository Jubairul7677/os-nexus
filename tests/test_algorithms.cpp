// The expected numbers come from the project proposal and from well-known textbook
// exercises (Silberschatz, Galvin, Gagne: Operating System Concepts).
#include <algorithm>
#include <cmath>

#include "algo/deadlock.hpp"
#include "algo/memory.hpp"
#include "algo/schedule_sim.hpp"
#include "test.hpp"

using namespace nexus;

namespace {

struct Averages {
  double waiting, turnaround, response;
};

// specs: {arrival, burst, priority} in ms
Averages run(const std::string& policy, const std::vector<std::vector<int>>& specs, PolicyOptions options = {}) {
  std::vector<TaskSpec> tasks;
  for (auto& s : specs)
    tasks.push_back({"P" + std::to_string(tasks.size() + 1), s[0] * 1000, s[1] * 1000, s.size() > 2 ? s[2] : 0, 0, 0});
  Json r = to_json(simulate(policy, options, tasks));
  auto round2 = [](double v) { return std::round(v * 100) / 100; };
  return {round2(r["avg_waiting"].num()), round2(r["avg_turnaround"].num()), round2(r["avg_response"].num())};
}

PolicyOptions quantum(int ms) { return {.quantum = ms * 1000}; }

}  // namespace

TEST(scheduling_example_from_the_proposal) {
  const std::vector<std::vector<int>> tasks{{0, 6}, {0, 4}, {0, 2}};
  CHECK_EQ(run("fcfs", tasks).waiting, 5.33);
  CHECK_EQ(run("fcfs", tasks).turnaround, 9.33);
  CHECK_EQ(run("sjf", tasks).waiting, 2.67);
  CHECK_EQ(run("sjf", tasks).turnaround, 6.67);
  CHECK_EQ(run("rr", tasks, quantum(2)).waiting, 5.33);
  CHECK_EQ(run("rr", tasks, quantum(2)).turnaround, 9.33);
}

TEST(scheduling_textbook_examples) {
  CHECK_EQ(run("fcfs", {{0, 24}, {0, 3}, {0, 3}}).waiting, 17.0);
  CHECK_EQ(run("fcfs", {{0, 3}, {0, 3}, {0, 24}}).waiting, 3.0);  // no convoy effect
  CHECK_EQ(run("rr", {{0, 24}, {0, 3}, {0, 3}}, quantum(4)).waiting, 5.67);
  CHECK_EQ(run("sjf", {{0, 6}, {0, 8}, {0, 7}, {0, 3}}).waiting, 7.0);
  CHECK_EQ(run("srtf", {{0, 8}, {1, 4}, {2, 9}, {3, 5}}).waiting, 6.5);
  CHECK_EQ(run("sjf", {{0, 8}, {1, 4}, {2, 9}, {3, 5}}).waiting, 7.75);
  CHECK_EQ(run("priority", {{0, 10, 3}, {0, 1, 1}, {0, 2, 4}, {0, 1, 5}, {0, 5, 2}}).waiting, 8.2);
}

TEST(priority_can_be_preemptive_or_not) {
  const std::vector<std::vector<int>> tasks{{0, 10, 5}, {2, 3, 1}};
  CHECK_EQ(run("priority", tasks).waiting, 1.5);  // P2 interrupts: waits 3 and 0
  CHECK_EQ(run("priority", tasks, {.preemptive = false}).waiting, 4.0);  // P2 waits 8
}

TEST(aging_prevents_starvation) {
  // A steady stream of important tasks, and one unimportant task that wants to run.
  std::vector<TaskSpec> tasks{{"low", 0, 5000, 9, 0, 0}};
  for (int i = 0; i < 15; ++i) tasks.push_back({"high", i * 10000, 10000, 1, 0, 0});
  Us starved = simulate("priority", {}, tasks).tasks[0].finish;
  Us aged = simulate("priority", {.aging = 5000}, tasks).tasks[0].finish;
  CHECK_EQ(starved, 155'000);  // dead last
  CHECK(aged < 80'000);
}

TEST(mlfq_favours_interactive_tasks) {
  // 12 ms in total is little enough to stay above the batch task's queue.
  // Its I/O time must not be a multiple of the quantum, or Round Robin gets lucky every time.
  std::vector<TaskSpec> tasks{{"batch", 0, 200'000, 0, 0, 0}, {"interactive", 0, 12'000, 0, 2000, 8000}};
  auto waiting = [&](const char* policy) { return simulate(policy, {.quantum = 5000}, tasks).tasks[1].waiting; };
  CHECK(waiting("mlfq") < waiting("rr"));
}

TEST(mlfq_boost_resets_levels) {
  std::vector<TaskSpec> tasks{{"a", 0, 60'000, 0, 0, 0}, {"b", 30'000, 60'000, 0, 0, 0}};
  // Without a boost, the newcomer runs alone until it has sunk to a's level.
  auto first_return_of_a = [&](Us boost) {
    for (auto& s : simulate("mlfq", {.quantum = 8000, .boost = boost}, tasks).timeline)
      if (s.task == 0 && s.start > 30'000) return s.start;
    return kForever;
  };
  CHECK(first_return_of_a(10'000) < first_return_of_a(0));
}

TEST(fair_share_follows_priority) {
  std::vector<TaskSpec> tasks{{"normal", 0, 300'000, 0, 0, 0}, {"nice", 0, 300'000, 5, 0, 0}};
  RunResult r = simulate("fair", {.quantum = 2000}, tasks);
  // While both run, one nice step is worth 1.25x, so five steps are worth about 3x.
  Us normal_done = r.tasks[0].finish, nice_by_then = 0;
  for (auto& s : r.timeline)
    if (s.task == 1) nice_by_then += std::max<Us>(std::min(s.end, normal_done) - s.start, 0);
  double ratio = 300'000.0 / static_cast<double>(nice_by_then);
  CHECK(ratio > 2.8 && ratio < 3.3);
}

TEST(fair_share_is_exact_for_equals) {
  // Worked out in exact fractions. Rounding errors used to decide the ties in here.
  std::vector<TaskSpec> tasks{{"P1", 3000, 15'000, 1, 2000, 8000}, {"P2", 8000, 15'000, 5, 0, 0}, {"P3", 7000, 11'000, 9, 0, 0},
                              {"P4", 9000, 11'000, 4, 0, 0}, {"P5", 8000, 18'000, 6, 0, 0}};
  const Us expected[] = {74'000, 61'000, 75'000, 42'000, 72'000};
  RunResult r = simulate("fair", {.quantum = 3000}, tasks);
  for (size_t i = 0; i < 5; ++i) CHECK_EQ(r.tasks[i].finish, expected[i]);
}

TEST(every_policy_accounts_for_all_time) {
  std::vector<TaskSpec> tasks{{"a", 0, 12'000, 1, 2000, 6000}, {"b", 0, 40'000, 3, 0, 0}, {"c", 4000, 30'000, 5, 7000, 3000}, {"d", 10'000, 6000, 0, 0, 0}};
  for (auto& policy : policy_names()) {
    RunResult r = simulate(policy, {.quantum = 4000, .aging = 20'000, .boost = 50'000}, tasks);
    Us previous_end = 0;
    std::vector<Us> cpu(tasks.size(), 0);
    for (auto& s : r.timeline) {
      CHECK(s.start >= previous_end);  // one CPU: blocks never overlap
      previous_end = s.end;
      cpu[static_cast<size_t>(s.task)] += s.end - s.start;
    }
    for (auto& t : r.tasks) {
      CHECK_EQ(cpu[static_cast<size_t>(t.id)], t.spec.burst);
      CHECK_EQ(t.finish - t.spec.arrival, t.spec.burst + t.spec.io_total() + t.waiting);
    }
  }
}

TEST(scheduling_rejects_bad_input) {
  CHECK_THROWS(simulate("lottery", {}, {{"a", 0, 1000, 0, 0, 0}}), "unknown scheduling policy");
  CHECK_THROWS(tasks_from_json(Json::parse(R"({"tasks":[]})")), "at least one");
  CHECK_THROWS(tasks_from_json(Json::parse(R"({"tasks":[{"burst":0}]})")), "burst time above 0");
  CHECK_THROWS(tasks_from_json(Json::parse(R"({"tasks":[{"burst":-4}]})")), "between 0");
  CHECK_THROWS(options_from_json(Json::parse(R"({"quantum":0})")), "quantum must be above 0");
}

// --------------------------------------------------------------------- memory

namespace {
// Holes of 100, 500, 200, 300 and 600, separated by blocks that stay allocated.
Arena textbook_holes(Fit fit) {
  Arena arena(1704, 1, Fit::First);
  const int holes[] = {100, 500, 200, 300, 600};
  for (int i = 0; i < 5; ++i) {
    arena.allocate("hole" + std::to_string(i), static_cast<uint64_t>(holes[i]));
    if (i < 4) arena.allocate("wall" + std::to_string(i), 1);
  }
  Arena out(1704, 1, fit);
  for (auto& b : arena.blocks()) out.allocate(b.owner, b.size);
  for (int i = 0; i < 5; ++i) out.release("hole" + std::to_string(i));
  return out;
}
uint64_t start_of(const Arena& arena, const std::string& owner) {
  for (auto& b : arena.blocks())
    if (b.owner == owner) return b.start;
  return UINT64_MAX;
}
}  // namespace

TEST(allocation_textbook_example) {
  // Requests of 212, 417, 112 and 426. Only best fit can place all four.
  // The holes start at 0, 101, 602, 803 and 1104.
  Arena first = textbook_holes(Fit::First);
  CHECK(first.allocate("A", 212) && first.allocate("B", 417) && first.allocate("C", 112));
  CHECK(!first.allocate("D", 426));
  CHECK_EQ(start_of(first, "A"), 101u);
  CHECK_EQ(start_of(first, "B"), 1104u);
  CHECK_EQ(start_of(first, "C"), 313u);

  Arena best = textbook_holes(Fit::Best);
  CHECK(best.allocate("A", 212) && best.allocate("B", 417) && best.allocate("C", 112) && best.allocate("D", 426));
  CHECK_EQ(start_of(best, "A"), 803u);
  CHECK_EQ(start_of(best, "B"), 101u);
  CHECK_EQ(start_of(best, "C"), 602u);
  CHECK_EQ(start_of(best, "D"), 1104u);

  Arena worst = textbook_holes(Fit::Worst);
  CHECK(worst.allocate("A", 212) && worst.allocate("B", 417) && worst.allocate("C", 112));
  CHECK(!worst.allocate("D", 426));
  CHECK_EQ(start_of(worst, "A"), 1104u);
  CHECK_EQ(start_of(worst, "B"), 101u);
}

TEST(next_fit_continues_where_it_stopped) {
  Arena arena(1000, 1, Fit::Next);
  arena.allocate("a", 100);
  arena.allocate("b", 100);
  arena.release("a");
  arena.allocate("c", 50);  // first fit would reuse the hole at 0
  CHECK_EQ(start_of(arena, "c"), 200u);
  arena.allocate("d", 750);
  arena.allocate("e", 60);  // the end is full, so the search wraps around
  CHECK_EQ(start_of(arena, "e"), 0u);
}

TEST(fragmentation_and_compaction) {
  Arena arena(1000, 100, Fit::First);
  arena.allocate("a", 250);  // rounded up to 300
  arena.allocate("b", 300);
  arena.allocate("c", 400);
  CHECK_EQ(arena.internal_fragmentation(), 50u);
  arena.release("a");
  arena.release("c");
  CHECK_EQ(arena.free_total(), 700u);
  CHECK(!arena.allocate("d", 600));  // enough in total, but in two pieces
  CHECK(std::abs(arena.external_fragmentation() - (1 - 400.0 / 700)) < 1e-9);
  arena.compact();
  CHECK(arena.allocate("d", 600));
  CHECK_EQ(arena.external_fragmentation(), 0.0);
}

TEST(neighbouring_holes_are_joined) {
  Arena arena(300, 1, Fit::First);
  for (const char* name : {"a", "b", "c"}) arena.allocate(name, 100);
  arena.release("a");
  arena.release("c");
  arena.release("b");  // joins with both neighbours
  CHECK_EQ(arena.blocks().size(), size_t{1});
  CHECK_EQ(arena.largest_hole(), 300u);
}

namespace {
long faults(const std::vector<int>& refs, int frames, Replacement algorithm) {
  auto steps = replace_pages(refs, frames, algorithm);
  return std::count_if(steps.begin(), steps.end(), [](auto& s) { return s.fault; });
}
}  // namespace

TEST(page_replacement_textbook_example) {
  const std::vector<int> refs{7, 0, 1, 2, 0, 3, 0, 4, 2, 3, 0, 3, 2, 1, 2, 0, 1, 7, 0, 1};
  CHECK_EQ(faults(refs, 3, Replacement::Fifo), 15L);
  CHECK_EQ(faults(refs, 3, Replacement::Lru), 12L);
  CHECK_EQ(faults(refs, 3, Replacement::Optimal), 9L);
}

TEST(beladys_anomaly) {
  const std::vector<int> refs{1, 2, 3, 4, 1, 2, 5, 1, 2, 3, 4, 5};
  CHECK_EQ(faults(refs, 3, Replacement::Fifo), 9L);
  CHECK_EQ(faults(refs, 4, Replacement::Fifo), 10L);  // more memory, more faults
  CHECK(faults(refs, 4, Replacement::Lru) <= faults(refs, 3, Replacement::Lru));
  Json r = run_paging(Json::parse(R"({"references":[1,2,3,4,1,2,5,1,2,3,4,5],"frames":3})"));
  CHECK(r["results"].items()[0]["belady"].boolean());
  CHECK(!r["results"].items()[1]["belady"].boolean());
}

TEST(address_translation) {
  Json r = translate_address(Json::parse(R"({"address":8300,"page_size":4096,"table":[5,-1,3]})"));
  CHECK_EQ(r["page"].integer(), 2);
  CHECK_EQ(r["offset"].integer(), 108);
  CHECK_EQ(r["physical"].integer(), 3 * 4096 + 108);
  CHECK_EQ(translate_address(Json::parse(R"({"address":4096,"page_size":4096,"table":[5,-1]})"))["result"].str(), std::string("fault"));
  CHECK_EQ(translate_address(Json::parse(R"({"address":99999,"page_size":4096,"table":[5]})"))["result"].str(), std::string("segfault"));
  CHECK_THROWS(translate_address(Json::parse(R"({"address":1,"page_size":1000,"table":[]})")), "power of two");
}

// ------------------------------------------------------------------- deadlocks

namespace {
const Matrix kAllocation{{0, 1, 0}, {2, 0, 0}, {3, 0, 2}, {2, 1, 1}, {0, 0, 2}};
const Matrix kNeed{{7, 4, 3}, {1, 2, 2}, {6, 0, 0}, {0, 1, 1}, {4, 3, 1}};
const Row kAvailable{3, 3, 2};
}  // namespace

TEST(banker_textbook_example) {
  SafetyResult r = check_safety(kAvailable, kAllocation, kNeed);
  CHECK(r.safe);
  CHECK_EQ(r.order.size(), size_t{5});
  CHECK(r.order.back().work == (Row{10, 5, 7}));  // everything came back

  CHECK(request_resources(kAvailable, kAllocation, kNeed, 1, {1, 0, 2}).granted);
  // After that, P4 asking for (3,3,0) has to wait, and P0 asking for (0,2,0) is refused
  // although enough is available, because the state would become unsafe.
  Matrix allocation = kAllocation, need = kNeed;
  allocation[1] = {3, 0, 2};
  need[1] = {0, 2, 0};
  const Row available{2, 3, 0};
  CHECK(request_resources(available, allocation, need, 4, {3, 3, 0}).reason.find("not enough") != std::string::npos);
  RequestResult refused = request_resources(available, allocation, need, 0, {0, 2, 0});
  CHECK(!refused.granted);
  CHECK(refused.reason.find("deadlock possible") != std::string::npos);
  CHECK(request_resources(available, allocation, need, 1, {1, 0, 0}).reason.find("maximum") != std::string::npos);
}

TEST(banker_checks_its_input) {
  CHECK_THROWS(run_banker(Json::parse(R"({"available":[1],"allocation":[[2]],"max":[[1]]})")), "more than its declared maximum");
  CHECK_THROWS(run_banker(Json::parse(R"({"available":[1,1],"allocation":[[2]],"max":[[1,1]]})")), "wrong number of resources");
}

TEST(deadlock_from_the_proposal) {
  // P1 holds R2 and requests R1, while P2 holds R1 and requests R2.
  Json r = run_detection(Json::parse(R"({"processes":["P1","P2"],"resources":[{"name":"R1","instances":1},{"name":"R2","instances":1}],
      "held":[{"process":"P1","resource":"R2"},{"process":"P2","resource":"R1"}],
      "wanted":[{"process":"P1","resource":"R1"},{"process":"P2","resource":"R2"}]})"));
  CHECK(r["deadlock"].boolean());
  CHECK_EQ(r["stuck"].items().size(), size_t{2});
  CHECK_EQ(r["cycle"].items().size(), size_t{5});  // P1 R1 P2 R2 P1
}

TEST(a_cycle_is_not_always_a_deadlock) {
  // R2 has two instances, and P3, which holds one of them, wants nothing more.
  Json r = run_detection(Json::parse(R"({"processes":["P1","P2","P3"],"resources":[{"name":"R1","instances":1},{"name":"R2","instances":2}],
      "held":[{"process":"P1","resource":"R2"},{"process":"P2","resource":"R1"},{"process":"P3","resource":"R2"}],
      "wanted":[{"process":"P1","resource":"R1"},{"process":"P2","resource":"R2"}]})"));
  CHECK(!r["deadlock"].boolean());
  CHECK(!r["cycle"].items().empty());
}

TEST(find_cycle_returns_only_the_cycle) {
  CHECK(find_cycle({{"a", "b"}, {"b", "c"}, {"a", "c"}}).empty());
  auto cycle = find_cycle({{"start", "a"}, {"a", "b"}, {"b", "a"}});
  CHECK(cycle == (std::vector<std::string>{"a", "b", "a"}));
}
