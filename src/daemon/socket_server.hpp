// The local control socket used by the `nexus` command.
//
// It is a Unix socket of type SEQPACKET: like a stream it is connected and reliable,
// but it keeps message boundaries, so one send() is exactly one request and no length
// prefix or reassembly is needed.
#pragma once

#include <deque>
#include <map>
#include <string>

#include "daemon/api.hpp"

namespace nexus {

constexpr size_t kMaxMessage = 160 * 1024;

class SocketServer {
 public:
  SocketServer(EventLoop& loop, Api& api, const std::string& path);
  ~SocketServer();

 private:
  struct Client {
    UniqueFd fd;
    Caller caller;
    std::string follow;         // "", "event" or "output"
    std::string follow_service;
    std::deque<std::string> unsent;
  };

  void accept_client();
  void make_room();
  void on_readable(int id);
  void send(int id, const Json& message);
  void flush(int id);
  void drop(int id);

  static constexpr size_t kMaxClients = 100;

  EventLoop& loop_;
  Api& api_;
  std::string path_;
  UniqueFd listener_;
  // Clients are addressed by number, because a reply may be ready only after its
  // client has gone, and by then the descriptor may belong to someone else.
  std::map<int, Client> clients_;
  int next_id_ = 1;
};

}  // namespace nexus
