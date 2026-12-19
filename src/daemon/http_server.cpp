#include "daemon/http_server.hpp"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <stdexcept>

#include "util/sys.hpp"
#include "util/text.hpp"

namespace nexus {

namespace {

constexpr size_t kMaxHeader = 16 * 1024;
constexpr size_t kMaxBody = 256 * 1024;
constexpr size_t kMaxUnsent = 4 * 1024 * 1024;

std::string lower(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return s;
}

// Takes the same time wherever the first difference is, so that the token cannot be
// guessed character by character.
bool equal_constant_time(std::string_view a, std::string_view b) {
  if (a.size() != b.size()) return false;
  unsigned char difference = 0;
  for (size_t i = 0; i < a.size(); ++i) difference |= static_cast<unsigned char>(a[i] ^ b[i]);
  return difference == 0;
}

const char* status_text(int status) {
  switch (status) {
    case 200: return "OK";
    case 400: return "Bad Request";
    case 401: return "Unauthorized";
    case 403: return "Forbidden";
    case 404: return "Not Found";
    default: return "Error";
  }
}

const char* content_type(const std::string& file) {
  if (file.ends_with(".html")) return "text/html; charset=utf-8";
  if (file.ends_with(".css")) return "text/css; charset=utf-8";
  if (file.ends_with(".js")) return "text/javascript; charset=utf-8";
  if (file.ends_with(".svg")) return "image/svg+xml";
  if (file.ends_with(".woff2")) return "font/woff2";
  return "application/octet-stream";
}

}  // namespace

ParseResult parse_http(std::string& buffer, HttpRequest& out) {
  size_t end = buffer.find("\r\n\r\n");
  if (end == std::string::npos) return buffer.size() > kMaxHeader ? ParseResult::Invalid : ParseResult::Incomplete;
  if (end > kMaxHeader) return ParseResult::Invalid;
  out = {};
  std::string_view head(buffer.data(), end);
  size_t line_end = head.find("\r\n");
  std::vector<std::string> first = split_words(head.substr(0, line_end));
  if (first.size() != 3 || !first[2].starts_with("HTTP/1.") || !first[1].starts_with('/')) return ParseResult::Invalid;
  out.method = first[0];
  size_t question = first[1].find('?');
  out.path = first[1].substr(0, question);
  if (question != std::string::npos)
    for (auto& pair : split(std::string_view(first[1]).substr(question + 1), '&')) {
      size_t eq = pair.find('=');
      if (eq != std::string::npos) out.query[pair.substr(0, eq)] = pair.substr(eq + 1);
    }
  while (line_end != std::string_view::npos) {
    head.remove_prefix(line_end + 2);
    line_end = head.find("\r\n");
    std::string_view line = head.substr(0, line_end);
    size_t colon = line.find(':');
    if (colon == std::string_view::npos) return ParseResult::Invalid;
    out.headers[lower(std::string(line.substr(0, colon)))] = trim(line.substr(colon + 1));
  }
  size_t length = 0;
  if (auto it = out.headers.find("content-length"); it != out.headers.end()) {
    if (it->second.empty() || it->second.find_first_not_of("0123456789") != std::string::npos || it->second.size() > 9)
      return ParseResult::Invalid;
    length = static_cast<size_t>(std::atol(it->second.c_str()));
  }
  if (out.headers.contains("transfer-encoding") || length > kMaxBody) return ParseResult::Invalid;
  if (buffer.size() < end + 4 + length) return ParseResult::Incomplete;
  out.body = buffer.substr(end + 4, length);
  buffer.erase(0, end + 4 + length);
  return ParseResult::Complete;
}

HttpServer::HttpServer(EventLoop& loop, Api& api, int port, std::string web_dir, std::string token)
    : loop_(loop), api_(api), web_dir_(std::move(web_dir)), token_(std::move(token)), port_(std::to_string(port)),
      listener_(check(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0), "socket")) {
  int on = 1;
  ::setsockopt(listener_.get(), SOL_SOCKET, SO_REUSEADDR, &on, sizeof on);
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(static_cast<uint16_t>(port));
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(listener_.get(), reinterpret_cast<sockaddr*>(&address), sizeof address) != 0) {
    if (errno == EADDRINUSE)
      throw std::runtime_error("port " + port_ + " is used by another program. Choose another one, for example: --port " + std::to_string(port + 1));
    throw_errno("cannot use port " + port_);
  }
  check(::listen(listener_.get(), 32), "listen");
  loop_.watch(listener_.get(), EPOLLIN, [this](uint32_t) { accept_client(); });

  api_.add_listener([this](const std::string& type, const Json& message) {
    std::vector<int> interested;
    for (auto& [id, c] : clients_)
      if (c.streaming && (type != "output" || c.log_service == message["service"].str())) interested.push_back(id);
    if (interested.empty()) return;
    std::string data = message.dump();
    for (int id : interested) send_event(id, type, data);
  });
}

HttpServer::~HttpServer() {
  while (!clients_.empty()) drop(clients_.begin()->first);
  loop_.unwatch(listener_.get());
}

// Any local user may connect. Without a limit, one of them could use up all of the
// daemon's file descriptors. The oldest idle connection has to go first.
void HttpServer::make_room() {
  if (clients_.size() < kMaxClients) return;
  auto idle = std::find_if(clients_.begin(), clients_.end(), [](auto& entry) {
    const Client& c = entry.second;
    return !c.streaming && !c.busy;
  });
  drop(idle != clients_.end() ? idle->first : clients_.begin()->first);
}

void HttpServer::accept_client() {
  UniqueFd fd(::accept4(listener_.get(), nullptr, nullptr, SOCK_CLOEXEC | SOCK_NONBLOCK));
  if (!fd) return;
  make_room();
  int id = next_id_++;
  Client& c = clients_[id];
  c.fd = std::move(fd);
  loop_.watch(c.fd.get(), EPOLLIN, [this, id](uint32_t events) {
    if (events & EPOLLOUT) flush(id);
    if (clients_.contains(id) && (events & (EPOLLIN | EPOLLHUP | EPOLLERR))) on_readable(id);
  });
}

void HttpServer::on_readable(int id) {
  Client& c = clients_.at(id);
  char buf[16384];
  ssize_t n = ::recv(c.fd.get(), buf, sizeof buf, 0);
  if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
  if (n <= 0 || c.in.size() > kMaxHeader + kMaxBody) return drop(id);
  c.in.append(buf, static_cast<size_t>(n));
  serve(id);
}

// Handles the requests that have fully arrived, one at a time and in order.
void HttpServer::serve(int id) {
  for (auto it = clients_.find(id); it != clients_.end() && !it->second.busy && !it->second.streaming && !it->second.close_after;
       it = clients_.find(id)) {
    HttpRequest request;
    ParseResult result = parse_http(it->second.in, request);
    if (result == ParseResult::Incomplete) return;
    if (result == ParseResult::Invalid) {
      it->second.close_after = true;
      return respond(id, 400, "text/plain", "bad request");
    }
    handle(id, request);
  }
}

bool HttpServer::authorized(const HttpRequest& r) const {
  auto header = r.headers.find("x-nexus-token");
  if (header != r.headers.end()) return equal_constant_time(header->second, token_);
  // The browser's EventSource cannot set headers, so the stream sends it in the URL.
  auto query = r.query.find("token");
  return r.path == "/api/stream" && query != r.query.end() && equal_constant_time(query->second, token_);
}

void HttpServer::handle(int id, const HttpRequest& r) {
  auto host = r.headers.find("host");
  if (host == r.headers.end() || (host->second != "127.0.0.1:" + port_ && host->second != "localhost:" + port_))
    return respond(id, 403, "text/plain", "open the dashboard as http://localhost:" + port_);

  if (!r.path.starts_with("/api")) {
    if (r.method != "GET") return respond(id, 400, "text/plain", "bad request");
    return serve_file(id, r.path == "/" ? "/index.html" : r.path);
  }
  if (!authorized(r)) return respond(id, 401, "application/json", R"({"ok":false,"error":"bad token"})");

  Client& c = clients_.at(id);
  if (r.path == "/api/stream" && r.method == "GET") {
    c.streaming = true;
    if (auto log = r.query.find("log"); log != r.query.end()) c.log_service = log->second;
    c.out += "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n\r\n";
    return flush(id);
  }
  if (r.path != "/api" || r.method != "POST") return respond(id, 404, "text/plain", "not found");
  Json request;
  try {
    request = Json::parse(r.body);
  } catch (const std::exception& e) {
    return respond(id, 400, "application/json", Json::object({{"ok", false}, {"error", e.what()}}).dump());
  }
  c.busy = true;
  api_.handle(request, Caller{true}, [this, id](const Json& reply) {
    auto it = clients_.find(id);
    if (it == clients_.end()) return;  // the page was closed in the meantime
    it->second.busy = false;
    respond(id, 200, "application/json", reply.dump());
    // Continue with queued requests from the loop, not from inside this callback.
    loop_.post([this, id] { serve(id); });
  });
}

void HttpServer::serve_file(int id, const std::string& path) {
  // Only plain names directly inside web/: no subdirectories, so no "..".
  std::string name = path.substr(1);
  bool plain = !name.empty() && name[0] != '.' && std::all_of(name.begin(), name.end(), [](unsigned char c) {
    return std::isalnum(c) || c == '.' || c == '-' || c == '_';
  });
  auto content = plain ? read_file(web_dir_ + "/" + name) : std::nullopt;
  if (!content) return respond(id, 404, "text/plain", "not found");
  respond(id, 200, content_type(name), *content);
}

void HttpServer::respond(int id, int status, const std::string& type, const std::string& body) {
  auto it = clients_.find(id);
  if (it == clients_.end()) return;
  it->second.out += "HTTP/1.1 " + std::to_string(status) + " " + status_text(status) + "\r\nContent-Type: " + type +
                    "\r\nContent-Length: " + std::to_string(body.size()) +
                    "\r\nCache-Control: no-store"
                    "\r\nX-Content-Type-Options: nosniff"
                    "\r\nReferrer-Policy: no-referrer"
                    "\r\nContent-Security-Policy: default-src 'self'; style-src 'self' 'unsafe-inline'; frame-ancestors 'none'"
                    "\r\n\r\n" + body;
  flush(id);
}

void HttpServer::send_event(int id, const std::string& type, const std::string& data) {
  auto it = clients_.find(id);
  if (it == clients_.end()) return;
  if (it->second.out.size() > kMaxUnsent) return drop(id);  // it stopped reading; the page reconnects
  it->second.out += "event: " + type + "\ndata: " + data + "\n\n";
  flush(id);
}

void HttpServer::flush(int id) {
  auto it = clients_.find(id);
  if (it == clients_.end()) return;
  Client& c = it->second;
  while (!c.out.empty()) {
    ssize_t n = ::send(c.fd.get(), c.out.data(), c.out.size(), MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && errno != EAGAIN) return drop(id);
    if (n < 0) break;
    c.out.erase(0, static_cast<size_t>(n));
  }
  if (c.out.empty() && c.close_after) return drop(id);
  loop_.change(c.fd.get(), EPOLLIN | (c.out.empty() ? 0u : static_cast<uint32_t>(EPOLLOUT)));
}

void HttpServer::drop(int id) {
  auto it = clients_.find(id);
  if (it == clients_.end()) return;
  loop_.unwatch(it->second.fd.get());
  clients_.erase(it);
}

}  // namespace nexus
