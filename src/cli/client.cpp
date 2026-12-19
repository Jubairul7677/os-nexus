#include "cli/client.hpp"

#include <sys/socket.h>
#include <sys/un.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>

#include "util/sys.hpp"

namespace nexus {

Client::Client(const std::string& path) : fd_(check(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0), "socket")) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof address.sun_path) throw std::runtime_error("socket path is too long: " + path);
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  if (::connect(fd_.get(), reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
    if (errno == EACCES) throw std::runtime_error("no permission to open " + path + " (try sudo)");
    throw std::runtime_error("nexusd is not running (no answer at " + path + ")\nStart it with: sudo nexusd");
  }
}

void Client::send(const Json& request) {
  std::string text = request.dump();
  check(::send(fd_.get(), text.data(), text.size(), MSG_NOSIGNAL), "send to nexusd");
}

Json Client::receive() {
  std::string buffer(256 * 1024, '\0');
  ssize_t n;
  do n = ::recv(fd_.get(), buffer.data(), buffer.size(), 0);
  while (n < 0 && errno == EINTR);
  if (n <= 0) throw std::runtime_error("nexusd closed the connection");
  buffer.resize(static_cast<size_t>(n));
  return Json::parse(buffer);
}

Json Client::call(const Json& request) {
  send(request);
  Json reply = receive();
  if (!reply["ok"].boolean()) throw std::runtime_error(reply["error"].str("the daemon refused the request"));
  return reply;
}

}  // namespace nexus
