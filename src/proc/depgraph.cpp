#include "proc/depgraph.hpp"

#include <algorithm>
#include <functional>
#include <stdexcept>

#include "util/text.hpp"

namespace nexus {

std::vector<std::string> start_order(const DependencyGraph& graph) {
  // Depth-first search with three colours. Meeting a node that is still "Open" means
  // we have walked back into our own path, which is exactly a cycle.
  enum class Mark { New, Open, Done };
  std::map<std::string, Mark> marks;
  std::vector<std::string> order, path;

  std::function<void(const std::string&)> visit = [&](const std::string& name) {
    Mark& mark = marks[name];
    if (mark == Mark::Done) return;
    if (mark == Mark::Open) {
      std::vector<std::string> cycle(std::find(path.begin(), path.end(), name), path.end());
      cycle.push_back(name);
      throw std::runtime_error("dependency cycle: " + join(cycle, " -> "));
    }
    mark = Mark::Open;
    path.push_back(name);
    for (auto& dep : graph.at(name)) {
      if (!graph.contains(dep))
        throw std::runtime_error("service '" + name + "' depends on unknown service '" + dep + "'");
      visit(dep);
    }
    path.pop_back();
    marks[name] = Mark::Done;
    order.push_back(name);
  };
  for (auto& [name, deps] : graph) visit(name);
  return order;
}

}  // namespace nexus
