#include "daemon/socket_server.hpp"

#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <stdexcept>

#include "util/sys.hpp"

namespace nexus {

SocketServer::SocketServer(EventLoop& loop, Api& api, const std::string& path)
    : loop_(loop), api_(api), path_(path), listener_(check(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), "socket")) {
  sockaddr_un address{};
  address.sun_family = AF_UNIX;
  if (path.size() >= sizeof address.sun_path) throw std::runtime_error("socket path is too long: " + path);
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1);
  ::unlink(path.c_str());  // safe: the pid file lock guarantees that no other daemon uses it
  check(::bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), sizeof address), "bind " + path);
  // Everyone may connect. Who may do what is decided per client, see accept_client().
  check(::chmod(path.c_str(), 0666), "chmod " + path);
  check(::listen(listener_.get(), 16), "listen");
  loop_.watch(listener_.get(), EPOLLIN, [this](uint32_t) { accept_client(); });

  api_.add_listener([this](const std::string& type, const Json& message) {
    std::vector<int> interested;
    for (auto& [id, c] : clients_)
      if (c.follow == type && (c.follow_service.empty() || c.follow_service == message["service"].str())) interested.push_back(id);
    for (int id : interested) send(id, message);
  });
}

SocketServer::~SocketServer() {
  while (!clients_.empty()) drop(clients_.begin()->first);
  loop_.unwatch(listener_.get());
  ::unlink(path_.c_str());
}

// Any local user may connect. Without a limit, one of them could use up all of the
// daemon's file descriptors. The oldest idle connection has to go first.
void SocketServer::make_room() {
  if (clients_.size() < kMaxClients) return;
  auto idle = std::find_if(clients_.begin(), clients_.end(), [](auto& entry) {
    const Client& c = entry.second;
    return c.follow.empty();
  });
  drop(idle != clients_.end() ? idle->first : clients_.begin()->first);
}

void SocketServer::accept_client() {
  UniqueFd fd(::accept4(listener_.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
  if (!fd) return;
  make_room();
  // The kernel vouches for who is at the other end, so no password is needed and the
  // client cannot lie about it.
  ucred peer{};
  socklen_t size = sizeof peer;
  if (::getsockopt(fd.get(), SOL_SOCKET, SO_PEERCRED, &peer, &size) != 0) return;
  int id = next_id_++;
  Client& c = clients_[id];
  c.fd = std::move(fd);
  c.caller.may_control = peer.uid == 0 || peer.uid == ::geteuid();
  loop_.watch(c.fd.get(), EPOLLIN, [this, id](uint32_t events) {
    if (events & EPOLLOUT) flush(id);
    if (clients_.contains(id) && (events & (EPOLLIN | EPOLLHUP | EPOLLERR))) on_readable(id);
  });
}

void SocketServer::on_readable(int id) {
  Client& c = clients_.at(id);
  std::string buffer(kMaxMessage, '\0');
  ssize_t n = ::recv(c.fd.get(), buffer.data(), buffer.size(), 0);
  if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
  if (n <= 0) return drop(id);
  buffer.resize(static_cast<size_t>(n));
  Json request;
  try {
    request = Json::parse(buffer);
  } catch (const std::exception& e) {
    return send(id, Json::object({{"ok", false}, {"error", e.what()}}));
  }
  if (request["follow"].str() == "output" && !c.caller.may_control)
    return send(id, Json::object({{"ok", false}, {"error", "permission denied (try sudo)"}}));
  c.follow = request["follow"].str();
  c.follow_service = request["name"].str();
  api_.handle(request, c.caller, [this, id](const Json& reply) { send(id, reply); });
}

void SocketServer::send(int id, const Json& message) {
  auto it = clients_.find(id);
  if (it == clients_.end()) return;
  // A client that follows a log but does not read would make this queue grow for ever.
  if (it->second.unsent.size() > 1000) return drop(id);
  it->second.unsent.push_back(message.dump());
  flush(id);
}

void SocketServer::flush(int id) {
  Client& c = clients_.at(id);
  while (!c.unsent.empty()) {
    ssize_t n = ::send(c.fd.get(), c.unsent.front().data(), c.unsent.front().size(), MSG_NOSIGNAL);
    if (n < 0 && errno == EMSGSIZE) {
      c.unsent.front() = R"({"ok":false,"error":"the answer is too large"})";
      continue;
    }
    if (n < 0 && errno != EAGAIN) return drop(id);
    if (n < 0) break;
    c.unsent.pop_front();
  }
  loop_.change(c.fd.get(), EPOLLIN | (c.unsent.empty() ? 0u : static_cast<uint32_t>(EPOLLOUT)));
}

void SocketServer::drop(int id) {
  auto it = clients_.find(id);
  if (it == clients_.end()) return;
  loop_.unwatch(it->second.fd.get());
  clients_.erase(it);
}

}  // namespace nexus
