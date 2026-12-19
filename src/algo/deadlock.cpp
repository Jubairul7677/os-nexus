#include "algo/deadlock.hpp"

#include <algorithm>
#include <functional>
#include <map>
#include <stdexcept>

namespace nexus {

namespace {

bool fits(const Row& wanted, const Row& available) {
  for (size_t i = 0; i < wanted.size(); ++i)
    if (wanted[i] > available[i]) return false;
  return true;
}

void add(Row& to, const Row& what, int sign = 1) {
  for (size_t i = 0; i < to.size(); ++i) to[i] += sign * what[i];
}

}  // namespace

SafetyResult check_safety(const Row& available, const Matrix& allocation, const Matrix& need) {
  // Imagine the worst case, where everyone asks for everything they may still need.
  // Whoever can be satisfied finishes and returns its resources, which may be enough
  // for the next one. The state is safe if this way everybody finishes.
  SafetyResult result;
  Row work = available;
  std::vector<bool> done(allocation.size(), false);
  for (bool progress = true; progress;) {
    progress = false;
    for (size_t p = 0; p < allocation.size(); ++p) {
      if (done[p] || !fits(need[p], work)) continue;
      add(work, allocation[p]);
      done[p] = progress = true;
      result.order.push_back({static_cast<int>(p), work});
    }
  }
  for (size_t p = 0; p < done.size(); ++p)
    if (!done[p]) result.stuck.push_back(static_cast<int>(p));
  result.safe = result.stuck.empty();
  return result;
}

RequestResult request_resources(const Row& available, const Matrix& allocation, const Matrix& need, int process, const Row& request) {
  size_t p = static_cast<size_t>(process);
  if (!fits(request, need.at(p))) return {false, "it asks for more than the maximum it declared", {}};
  if (!fits(request, available)) return {false, "it has to wait: not enough is available right now", {}};
  Row free = available;
  Matrix held = allocation, left = need;
  add(free, request, -1);
  add(held[p], request);
  add(left[p], request, -1);
  SafetyResult after = check_safety(free, held, left);
  return {after.safe, after.safe ? "the state stays safe" : "it has to wait: granting it would make a deadlock possible", after};
}

std::vector<std::string> find_cycle(const std::vector<Edge>& edges) {
  std::map<std::string, std::vector<std::string>> next;
  for (auto& e : edges) next[e.from].push_back(e.to);
  std::map<std::string, int> mark;  // 0 new, 1 on the current path, 2 done
  std::vector<std::string> path;
  std::function<bool(const std::string&)> visit = [&](const std::string& node) {
    if (mark[node] == 2) return false;
    path.push_back(node);
    if (mark[node] == 1) return true;
    mark[node] = 1;
    if (auto it = next.find(node); it != next.end())
      for (auto& to : it->second)
        if (visit(to)) return true;
    mark[node] = 2;
    path.pop_back();
    return false;
  };
  for (auto& e : edges)
    if (visit(e.from)) {
      path.erase(path.begin(), std::find(path.begin(), path.end(), path.back()));
      return path;  // starts and ends with the same node
    }
  return {};
}

// ------------------------------------------------------------- request handlers

namespace {

Row read_row(const Json& json, size_t width, const char* what) {
  Row row;
  for (auto& item : json.items()) {
    int64_t n = item.integer(-1);
    if (n < 0 || n > 1'000'000) throw std::invalid_argument(std::string(what) + " must contain numbers from 0 up");
    row.push_back(static_cast<int>(n));
  }
  if (row.empty() || (width && row.size() != width))
    throw std::invalid_argument(std::string(what) + " has the wrong number of resources");
  return row;
}

Matrix read_matrix(const Json& json, size_t width, const char* what) {
  Matrix out;
  for (auto& row : json.items()) out.push_back(read_row(row, width, what));
  if (out.empty() || out.size() > 20) throw std::invalid_argument("enter between 1 and 20 processes");
  return out;
}

Json numbers(const Row& row) { return Json(Json::Array(row.begin(), row.end())); }

Json matrix(const Matrix& m) {
  Json out = Json::array();
  for (auto& row : m) out.push(numbers(row));
  return out;
}

Json to_json(const SafetyResult& r) {
  Json order = Json::array();
  for (auto& s : r.order) order.push(Json::object({{"process", s.process}, {"work", numbers(s.work)}}));
  return Json::object({{"safe", r.safe}, {"order", order}, {"stuck", numbers(r.stuck)}});
}

}  // namespace

Json run_banker(const Json& r) {
  Row available = read_row(r["available"], 0, "available");
  Matrix allocation = read_matrix(r["allocation"], available.size(), "allocation");
  Matrix need = read_matrix(r["max"], available.size(), "maximum");
  if (need.size() != allocation.size()) throw std::invalid_argument("allocation and maximum need the same processes");
  for (size_t p = 0; p < need.size(); ++p) {
    if (!fits(allocation[p], need[p]))
      throw std::invalid_argument("process " + std::to_string(p) + " holds more than its declared maximum");
    add(need[p], allocation[p], -1);  // need = maximum - allocation
  }
  Json out = Json::object({{"need", matrix(need)}, {"state", to_json(check_safety(available, allocation, need))}});
  if (r["request"].is_object()) {
    int64_t process = r["request"]["process"].integer(-1);
    if (process < 0 || process >= static_cast<int64_t>(need.size())) throw std::invalid_argument("no such process");
    Row amount = read_row(r["request"]["amount"], available.size(), "request");
    RequestResult result = request_resources(available, allocation, need, static_cast<int>(process), amount);
    out.set("request", Json::object({{"granted", result.granted}, {"reason", result.reason}, {"after", to_json(result.after)}}));
  }
  return out;
}

Json run_detection(const Json& r) {
  // {"processes":[..],"resources":[{"name","instances"}],"held":[{process,resource}],"wanted":[..]}
  std::vector<std::string> processes = r["processes"].string_list();
  std::map<std::string, size_t> process_index, resource_index;
  for (auto& p : processes) process_index.emplace(p, process_index.size());
  Row available;
  for (auto& item : r["resources"].items()) {
    int64_t count = item["instances"].integer(1);
    if (count < 1 || count > 1000) throw std::invalid_argument("a resource needs between 1 and 1000 instances");
    resource_index.emplace(item["name"].str(), resource_index.size());
    available.push_back(static_cast<int>(count));
  }
  for (auto& p : processes)
    if (resource_index.contains(p)) throw std::invalid_argument("'" + p + "' is both a process and a resource");
  if (processes.empty() || available.empty()) throw std::invalid_argument("add at least one process and one resource");
  if (processes.size() > 20 || available.size() > 20) throw std::invalid_argument("at most 20 processes and 20 resources");

  Matrix held(processes.size(), Row(available.size(), 0)), wanted = held;
  std::vector<Edge> edges;
  auto read_edges = [&](const char* key, Matrix& into, bool holds) {
    for (auto& item : r[key].items()) {
      std::string p = item["process"].str(), res = item["resource"].str();
      if (!process_index.contains(p) || !resource_index.contains(res))
        throw std::invalid_argument("an edge refers to something that does not exist: " + p + ", " + res);
      ++into[process_index[p]][resource_index[res]];
      edges.push_back(holds ? Edge{res, p} : Edge{p, res});
    }
  };
  read_edges("held", held, true);
  read_edges("wanted", wanted, false);
  for (auto& row : held) add(available, row, -1);
  for (auto& [name, i] : resource_index)
    if (available[i] < 0) throw std::invalid_argument("'" + name + "' is held more often than it has instances");

  // Detection is the safety check with what is *requested now* instead of what might
  // still be needed. A cycle alone proves a deadlock only if every resource in it has
  // a single instance, so this check gives the verdict and the cycle illustrates it.
  SafetyResult state = check_safety(available, held, wanted);
  Json stuck = Json::array();
  for (int p : state.stuck) stuck.push(processes[static_cast<size_t>(p)]);
  Json order = Json::array();
  for (auto& s : state.order) order.push(processes[static_cast<size_t>(s.process)]);
  return Json::object({{"deadlock", !state.safe}, {"stuck", stuck}, {"order", order}, {"cycle", Json::strings(find_cycle(edges))}});
}

}  // namespace nexus
