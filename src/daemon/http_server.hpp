// A small HTTP server for the dashboard. It knows exactly three kinds of request:
//
//   GET  /<file>       a file from the web/ directory
//   POST /api          one JSON request, answered by Api
//   GET  /api/stream   live updates as server-sent events, for as long as the page is open
//
// The dashboard can start and kill programs, so access is guarded three times: the
// server listens on this computer only, every API request must carry a secret token,
// and the Host header must be local. The last one stops a hostile web page from
// reaching us through a domain name that it points at 127.0.0.1 (DNS rebinding).
#pragma once

#include <map>
#include <string>
#include <string_view>

#include "daemon/api.hpp"

namespace nexus {

struct HttpRequest {
  std::string method;
  std::string path;
  std::map<std::string, std::string> query;
  std::map<std::string, std::string> headers;  // names in lower case
  std::string body;
};

// Takes one complete request off the front of `buffer`.
enum class ParseResult { Incomplete, Complete, Invalid };
ParseResult parse_http(std::string& buffer, HttpRequest& out);

class HttpServer {
 public:
  HttpServer(EventLoop& loop, Api& api, int port, std::string web_dir, std::string token);
  ~HttpServer();

 private:
  struct Client {
    UniqueFd fd;
    std::string in;
    std::string out;
    bool streaming = false;
    bool busy = false;       // waiting for a reply, further requests have to wait
    bool close_after = false;
    std::string log_service;  // whose output the page is showing
  };

  void accept_client();
  void make_room();
  void on_readable(int id);
  void serve(int id);
  void handle(int id, const HttpRequest& request);
  void serve_file(int id, const std::string& path);
  void respond(int id, int status, const std::string& type, const std::string& body);
  void send_event(int id, const std::string& type, const std::string& data);
  bool authorized(const HttpRequest& request) const;
  void flush(int id);
  void drop(int id);

  static constexpr size_t kMaxClients = 100;

  EventLoop& loop_;
  Api& api_;
  std::string web_dir_;
  std::string token_;
  std::string port_;
  UniqueFd listener_;
  std::map<int, Client> clients_;
  int next_id_ = 1;
};

}  // namespace nexus
