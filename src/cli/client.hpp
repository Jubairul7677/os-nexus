// The client's side of the control socket.
#pragma once

#include <functional>
#include <string>

#include "util/fd.hpp"
#include "util/json.hpp"

namespace nexus {

class Client {
 public:
  explicit Client(const std::string& socket_path);  // throws if no daemon is listening

  void send(const Json& request);
  Json receive();                    // throws when the daemon closes the connection
  Json call(const Json& request);    // throws std::runtime_error if the answer is an error

 private:
  UniqueFd fd_;
};

}  // namespace nexus
