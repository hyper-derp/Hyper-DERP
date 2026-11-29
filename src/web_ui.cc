/// @file web_ui.cc
/// @brief Web UI HTTP server: embedded SPA + JSON API.
///
/// Security model:
///  - Every /api route except /api/session and /api/login needs
///    a session cookie (HttpOnly, SameSite=Strict).
///  - Every mutating request also needs the session's CSRF token
///    in the X-CSRF-Token header. Browsers can't add that header
///    cross-origin without a CORS preflight, which this server
///    never approves.
///  - Responses carry a strict CSP (no inline script, same-origin
///    only), nosniff, no-referrer and frame-ancestors 'none'.

#include "hyper_derp/web_ui.h"

#include <crow.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <spdlog/spdlog.h>

#include <atomic>
#include <cerrno>
#include <cstring>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "web_ui_assets.h"

namespace hyper_derp {

// -- Traffic ring -------------------------------------------

void WebTrafficRing::Add(uint64_t rx_bytes, uint64_t tx_bytes,
                         double dt_s) {
  if (!primed_) {
    primed_ = true;
    last_rx_ = rx_bytes;
    last_tx_ = tx_bytes;
    return;
  }
  Sample s;
  if (dt_s > 0 && rx_bytes >= last_rx_ && tx_bytes >= last_tx_) {
    s.rx_bps = static_cast<uint64_t>(
        static_cast<double>(rx_bytes - last_rx_) * 8 / dt_s);
    s.tx_bps = static_cast<uint64_t>(
        static_cast<double>(tx_bytes - last_tx_) * 8 / dt_s);
  }
  last_rx_ = rx_bytes;
  last_tx_ = tx_bytes;
  slots_[head_] = s;
  head_ = (head_ + 1) % kSlots;
  if (count_ < kSlots) count_++;
}

std::vector<WebTrafficRing::Sample> WebTrafficRing::Snapshot()
    const {
  std::vector<Sample> out;
  out.reserve(count_);
  int start = (head_ - count_ + kSlots) % kSlots;
  for (int i = 0; i < count_; i++) {
    out.push_back(slots_[(start + i) % kSlots]);
  }
  return out;
}

// -- Server -------------------------------------------------

struct WebUi {
  crow::SimpleApp app;
  std::thread thread;
  std::thread sampler;
  WebAuth* auth = nullptr;
  WebUiBackend* backend = nullptr;
  WebUiConfig config;
  bool tls = false;

  std::mutex traffic_mu;
  WebTrafficRing traffic;

  std::mutex stop_mu;
  std::condition_variable stop_cv;
  bool stopping = false;
};

namespace {

constexpr const char* kCookie = "hd_session";

constexpr const char* kCsp =
    "default-src 'self'; img-src 'self' data:; "
    "style-src 'self'; script-src 'self'; connect-src 'self'; "
    "frame-ancestors 'none'; base-uri 'none'; form-action 'self'";

void Harden(crow::response* r) {
  r->set_header("Content-Security-Policy", kCsp);
  r->set_header("X-Content-Type-Options", "nosniff");
  r->set_header("Referrer-Policy", "no-referrer");
  r->set_header("X-Frame-Options", "DENY");
}

crow::response Json(int code, const crow::json::wvalue& j) {
  crow::response r(code, j.dump());
  r.set_header("Content-Type", "application/json");
  r.set_header("Cache-Control", "no-store");
  Harden(&r);
  return r;
}

crow::response Error(int code, const std::string& err,
                     const std::string& message) {
  crow::json::wvalue j;
  j["error"] = err;
  j["message"] = message;
  return Json(code, j);
}

crow::response FromOp(const WebOpResult& res) {
  if (!res.ok) return Error(res.status, res.code, res.message);
  crow::json::wvalue j;
  j["ok"] = true;
  return Json(200, j);
}

/// Value of cookie `name` in a Cookie header, or empty.
std::string CookieValue(const std::string& header,
                        std::string_view name) {
  size_t pos = 0;
  while (pos < header.size()) {
    while (pos < header.size() &&
           (header[pos] == ' ' || header[pos] == ';')) {
      pos++;
    }
    size_t eq = header.find('=', pos);
    size_t end = header.find(';', pos);
    if (end == std::string::npos) end = header.size();
    if (eq != std::string::npos && eq < end &&
        std::string_view(header).substr(pos, eq - pos) == name) {
      return header.substr(eq + 1, end - eq - 1);
    }
    pos = end + 1;
  }
  return {};
}

std::string SessionToken(const crow::request& req) {
  return CookieValue(req.get_header_value("Cookie"), kCookie);
}

bool Authed(WebUi* ui, const crow::request& req) {
  return ui->auth->Session(SessionToken(req)).has_value();
}

bool CsrfOk(WebUi* ui, const crow::request& req) {
  return ui->auth->CheckCsrf(SessionToken(req),
                             req.get_header_value("X-CSRF-Token"));
}

/// Parses a JSON object body; nullopt-like empty rvalue on
/// failure (check with `!body`).
crow::json::rvalue Body(const crow::request& req) {
  return crow::json::load(req.body);
}

std::string Str(const crow::json::rvalue& j, const char* key) {
  if (!j || j.t() != crow::json::type::Object || !j.has(key) ||
      j[key].t() != crow::json::type::String) {
    return {};
  }
  return std::string(j[key].s());
}

/// Common gate for API handlers: a logged-in session, and for
/// mutating handlers the CSRF header too. Returns an error
/// response, or nullopt to proceed.
std::optional<crow::response> Gate(WebUi* ui,
                                   const crow::request& req,
                                   bool mutating) {
  if (!Authed(ui, req)) {
    return Error(401, "unauthenticated", "log in first");
  }
  if (mutating && !CsrfOk(ui, req)) {
    return Error(403, "csrf", "missing or invalid CSRF token");
  }
  return std::nullopt;
}

// Crow deduces the route signature from operator(), so the
// wrappers need concrete parameter lists (no generic lambdas).
template <typename F>
auto Guard(WebUi* ui, bool mutating, F f) {
  return [ui, mutating, f](const crow::request& req) {
    if (auto deny = Gate(ui, req, mutating)) return std::move(*deny);
    return f(req);
  };
}

template <typename F>
auto GuardArg(WebUi* ui, bool mutating, F f) {
  return [ui, mutating, f](const crow::request& req,
                           const std::string& arg) {
    if (auto deny = Gate(ui, req, mutating)) return std::move(*deny);
    return f(req, arg);
  };
}

crow::json::wvalue StatusJson(const WebStatus& s,
                              const WebUiConfig& cfg) {
  crow::json::wvalue j;
  j["mode"] = s.mode;
  j["version"] = s.version;
  j["hostname"] = s.hostname;
  j["public_host"] = cfg.public_host;
  j["uptime_s"] = s.uptime_s;
  j["port"] = s.port;
  j["tls"] = s.tls;
  j["workers"] = s.workers;
  j["peers_active"] = s.peers_active;
  j["rx_bytes"] = s.rx_bytes;
  j["tx_bytes"] = s.tx_bytes;
  j["hd_enabled"] = s.hd_enabled;
  j["hd_enroll_mode"] = s.hd_enroll_mode;
  j["hd_pending"] = s.hd_pending;
  if (s.mode == "wireguard") {
    j["wg"]["xdp_attached"] = s.wg_xdp_attached;
    j["wg"]["rx_packets"] = s.wg_rx_packets;
    j["wg"]["fwd_packets"] = s.wg_fwd_packets;
    j["wg"]["drops"] = s.wg_drops;
    j["wg"]["peer_count"] = s.wg_peer_count;
    j["wg"]["link_count"] = s.wg_link_count;
  }
  return j;
}

void RegisterStatic(WebUi* ui) {
  CROW_ROUTE(ui->app, "/")
  ([]() {
    const WebAsset& a = WebAssetIndex();
    crow::response r(200, std::string(
        reinterpret_cast<const char*>(a.data), a.size));
    r.set_header("Content-Type", a.type);
    r.set_header("Cache-Control", "no-cache");
    Harden(&r);
    return r;
  });
  CROW_ROUTE(ui->app, "/<path>")
  ([](const std::string& path) {
    const WebAsset* a = WebAssetFind(path);
    if (!a) {
      crow::response r(404, "not found");
      Harden(&r);
      return r;
    }
    crow::response r(200, std::string(
        reinterpret_cast<const char*>(a->data), a->size));
    r.set_header("Content-Type", a->type);
    r.set_header("Cache-Control", "no-cache");
    Harden(&r);
    return r;
  });
}

void RegisterAuth(WebUi* ui) {
  CROW_ROUTE(ui->app, "/api/session")
  ([ui](const crow::request& req) {
    auto s = ui->auth->Session(SessionToken(req));
    crow::json::wvalue j;
    j["authenticated"] = s.has_value();
    if (s) j["csrf"] = s->csrf;
    return Json(200, j);
  });

  CROW_ROUTE(ui->app, "/api/login").methods("POST"_method)
  ([ui](const crow::request& req) {
    auto body = Body(req);
    std::string pw = Str(body, "password");
    std::string tok;
    switch (ui->auth->Login(req.remote_ip_address, pw, &tok)) {
      case WebLoginResult::kLockedOut:
        spdlog::warn("web ui: login locked out for {}",
                     req.remote_ip_address);
        return Error(429, "locked_out",
                     "too many failed logins; try again in a few "
                     "minutes");
      case WebLoginResult::kBadPassword:
        spdlog::warn("web ui: failed login from {}",
                     req.remote_ip_address);
        return Error(401, "bad_password", "wrong password");
      case WebLoginResult::kOk:
        break;
    }
    auto s = ui->auth->Session(tok);
    crow::json::wvalue j;
    j["authenticated"] = true;
    j["csrf"] = s ? s->csrf : "";
    auto r = Json(200, j);
    std::string cookie = std::string(kCookie) + "=" + tok +
                         "; Path=/; HttpOnly; SameSite=Strict; "
                         "Max-Age=" +
                         std::to_string(kWebSessionTtlSec);
    if (ui->tls) cookie += "; Secure";
    r.set_header("Set-Cookie", cookie);
    spdlog::info("web ui: login from {}", req.remote_ip_address);
    return r;
  });

  CROW_ROUTE(ui->app, "/api/logout").methods("POST"_method)
  (Guard(ui, true, [ui](const crow::request& req) {
    ui->auth->Logout(SessionToken(req));
    auto r = Json(200, crow::json::wvalue{{"ok", true}});
    r.set_header("Set-Cookie",
                 std::string(kCookie) +
                     "=; Path=/; HttpOnly; SameSite=Strict; "
                     "Max-Age=0");
    return r;
  }));

  CROW_ROUTE(ui->app, "/api/password").methods("POST"_method)
  (Guard(ui, true, [ui](const crow::request& req) {
    auto body = Body(req);
    std::string cur = Str(body, "current");
    std::string next = Str(body, "new");
    if (next.size() < kWebMinPasswordLen) {
      return Error(400, "too_short",
                   "the new password needs at least " +
                       std::to_string(kWebMinPasswordLen) +
                       " characters");
    }
    if (!ui->auth->ChangePassword(cur, next, SessionToken(req))) {
      return Error(403, "bad_password",
                   "current password is wrong");
    }
    std::string path = ui->config.password_file;
    bool saved = !path.empty() &&
                 WebSavePasswordHash(path, ui->auth->PasswordHash());
    if (!saved) {
      spdlog::warn("web ui: password changed but could not be "
                   "saved to {}; it reverts on restart",
                   path.empty() ? "(no file)" : path);
    }
    crow::json::wvalue j;
    j["ok"] = true;
    j["persisted"] = saved;
    return Json(200, j);
  }));
}

void RegisterStatus(WebUi* ui) {
  CROW_ROUTE(ui->app, "/api/status")
  (Guard(ui, false, [ui](const crow::request&) {
    return Json(200, StatusJson(ui->backend->Status(), ui->config));
  }));

  CROW_ROUTE(ui->app, "/api/traffic")
  (Guard(ui, false, [ui](const crow::request&) {
    std::vector<WebTrafficRing::Sample> snap;
    {
      std::lock_guard lock(ui->traffic_mu);
      snap = ui->traffic.Snapshot();
    }
    crow::json::wvalue::list rx;
    crow::json::wvalue::list tx;
    for (const auto& s : snap) {
      rx.emplace_back(s.rx_bps);
      tx.emplace_back(s.tx_bps);
    }
    crow::json::wvalue j;
    j["interval_s"] = 1;
    j["rx_bps"] = std::move(rx);
    j["tx_bps"] = std::move(tx);
    return Json(200, j);
  }));
}

void RegisterDerp(WebUi* ui) {
  CROW_ROUTE(ui->app, "/api/derp/peers")
  (Guard(ui, false, [ui](const crow::request&) {
    crow::json::wvalue::list peers;
    for (const auto& p : ui->backend->DerpPeers()) {
      crow::json::wvalue pj;
      pj["key"] = p.key;
      pj["worker"] = p.worker;
      pj["protocol"] = p.protocol;
      peers.push_back(std::move(pj));
    }
    crow::json::wvalue j;
    j["peers"] = std::move(peers);
    return Json(200, j);
  }));

  CROW_ROUTE(ui->app, "/api/hd/peers")
  (Guard(ui, false, [ui](const crow::request&) {
    crow::json::wvalue::list peers;
    for (const auto& p : ui->backend->HdPeers()) {
      crow::json::wvalue pj;
      pj["key"] = p.key;
      pj["state"] = p.state;
      pj["peer_id"] = p.peer_id;
      pj["connected"] = p.connected;
      peers.push_back(std::move(pj));
    }
    crow::json::wvalue j;
    j["peers"] = std::move(peers);
    return Json(200, j);
  }));

  CROW_ROUTE(ui->app, "/api/hd/peers/<string>/approve")
      .methods("POST"_method)
  (GuardArg(ui, true, [ui](const crow::request&,
                           const std::string& key) {
    return FromOp(ui->backend->HdApprove(key));
  }));

  CROW_ROUTE(ui->app, "/api/hd/peers/<string>/deny")
      .methods("POST"_method)
  (GuardArg(ui, true, [ui](const crow::request&,
                           const std::string& key) {
    return FromOp(ui->backend->HdDeny(key));
  }));

  CROW_ROUTE(ui->app, "/api/hd/peers/<string>")
      .methods("DELETE"_method)
  (GuardArg(ui, true, [ui](const crow::request&,
                           const std::string& key) {
    return FromOp(ui->backend->HdRevoke(key));
  }));
}

void RegisterWg(WebUi* ui) {
  CROW_ROUTE(ui->app, "/api/wg/peers").methods("GET"_method)
  (Guard(ui, false, [ui](const crow::request&) {
    crow::json::wvalue::list peers;
    for (const auto& p : ui->backend->WgPeers()) {
      crow::json::wvalue pj;
      pj["name"] = p.name;
      pj["endpoint"] = p.endpoint;
      pj["label"] = p.label;
      pj["has_pubkey"] = !p.pubkey_b64.empty();
      pj["pubkey"] = p.pubkey_b64;
      pj["linked_to"] = p.linked_to;
      pj["last_seen_ns"] = p.last_seen_ns;
      pj["rx_bytes"] = p.rx_bytes;
      pj["fwd_bytes"] = p.fwd_bytes;
      pj["drop_no_link"] = p.drop_no_link;
      pj["drop_pubkey_mismatch"] = p.drop_pubkey_mismatch;
      peers.push_back(std::move(pj));
    }
    crow::json::wvalue j;
    j["peers"] = std::move(peers);
    return Json(200, j);
  }));

  CROW_ROUTE(ui->app, "/api/wg/peers").methods("POST"_method)
  (Guard(ui, true, [ui](const crow::request& req) {
    auto body = Body(req);
    std::string name = Str(body, "name");
    std::string endpoint = Str(body, "endpoint");
    if (name.empty() || endpoint.empty()) {
      return Error(400, "missing_field",
                   "name and endpoint are required");
    }
    auto res = ui->backend->WgPeerAdd(name, endpoint,
                                      Str(body, "label"));
    if (!res.ok) return FromOp(res);
    std::string key = Str(body, "pubkey");
    if (!key.empty()) {
      auto kres = ui->backend->WgPeerKey(name, key);
      if (!kres.ok) {
        // Roll back so a typo in the key doesn't leave a
        // half-configured peer behind.
        ui->backend->WgPeerRemove(name);
        return FromOp(kres);
      }
    }
    return FromOp(res);
  }));

  CROW_ROUTE(ui->app, "/api/wg/peers/<string>")
      .methods("DELETE"_method)
  (GuardArg(ui, true, [ui](const crow::request&,
                           const std::string& name) {
    return FromOp(ui->backend->WgPeerRemove(name));
  }));

  CROW_ROUTE(ui->app, "/api/wg/peers/<string>/pubkey")
      .methods("PUT"_method)
  (GuardArg(ui, true, [ui](const crow::request& req,
                           const std::string& name) {
    return FromOp(
        ui->backend->WgPeerKey(name, Str(Body(req), "pubkey")));
  }));

  CROW_ROUTE(ui->app, "/api/wg/peers/<string>/config")
  (GuardArg(ui, false, [ui](const crow::request& req,
                            const std::string& name) {
    auto param = [&](const char* k) {
      const char* v = req.url_params.get(k);
      return std::string(v ? v : "");
    };
    WgRelayConfigHints hints;
    hints.address = param("address");
    hints.allowed_ips = param("allowed_ips");
    std::string text =
        ui->backend->WgPeerConfig(name, param("endpoint"), hints);
    if (text.empty()) {
      return Error(404, "wg_peer_unknown", "no peer with that name");
    }
    crow::json::wvalue j;
    j["config"] = text;
    return Json(200, j);
  }));

  CROW_ROUTE(ui->app, "/api/wg/links").methods("GET"_method)
  (Guard(ui, false, [ui](const crow::request&) {
    crow::json::wvalue::list links;
    for (const auto& l : ui->backend->WgLinks()) {
      crow::json::wvalue lj;
      lj["a"] = l.a;
      lj["b"] = l.b;
      links.push_back(std::move(lj));
    }
    crow::json::wvalue j;
    j["links"] = std::move(links);
    return Json(200, j);
  }));

  CROW_ROUTE(ui->app, "/api/wg/links").methods("POST"_method)
  (Guard(ui, true, [ui](const crow::request& req) {
    auto body = Body(req);
    return FromOp(ui->backend->WgLinkAdd(Str(body, "a"),
                                         Str(body, "b")));
  }));

  CROW_ROUTE(ui->app, "/api/wg/links").methods("DELETE"_method)
  (Guard(ui, true, [ui](const crow::request& req) {
    const char* a = req.url_params.get("a");
    const char* b = req.url_params.get("b");
    if (!a || !b) {
      return Error(400, "missing_field", "a and b are required");
    }
    return FromOp(ui->backend->WgLinkRemove(a, b));
  }));

  CROW_ROUTE(ui->app, "/api/wg/blocklist")
  (Guard(ui, false, [ui](const crow::request&) {
    crow::json::wvalue::list rows;
    for (const auto& b : ui->backend->WgBlocklist()) {
      crow::json::wvalue bj;
      bj["ip"] = b.ip;
      bj["seconds_left"] = b.seconds_left;
      bj["total_strikes"] = b.total_strikes;
      rows.push_back(std::move(bj));
    }
    crow::json::wvalue j;
    j["blocked"] = std::move(rows);
    return Json(200, j);
  }));
}

/// Checks that `bind:port` can be bound, the way Crow will bind
/// it (SO_REUSEADDR). Crow reports "started" before it binds, so
/// this is how a port clash or a bad address is caught.
/// @returns empty on success, otherwise the reason.
std::string ProbeBind(const std::string& bind, uint16_t port) {
  sockaddr_storage ss{};
  socklen_t len = 0;
  int family = AF_INET;
  auto* v4 = reinterpret_cast<sockaddr_in*>(&ss);
  auto* v6 = reinterpret_cast<sockaddr_in6*>(&ss);
  if (inet_pton(AF_INET, bind.c_str(), &v4->sin_addr) == 1) {
    v4->sin_family = AF_INET;
    v4->sin_port = htons(port);
    len = sizeof(*v4);
  } else if (inet_pton(AF_INET6, bind.c_str(), &v6->sin6_addr) == 1) {
    family = AF_INET6;
    v6->sin6_family = AF_INET6;
    v6->sin6_port = htons(port);
    len = sizeof(*v6);
  } else {
    return "not an IP address";
  }
  int fd = ::socket(family, SOCK_STREAM | SOCK_CLOEXEC, 0);
  if (fd < 0) return strerror(errno);
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
  std::string err;
  if (::bind(fd, reinterpret_cast<sockaddr*>(&ss), len) != 0) {
    err = strerror(errno);
  }
  ::close(fd);
  return err;
}

void SamplerLoop(WebUi* ui) {
  auto last = std::chrono::steady_clock::now();
  std::unique_lock lock(ui->stop_mu);
  while (!ui->stopping) {
    ui->stop_cv.wait_for(lock, std::chrono::seconds(1));
    if (ui->stopping) break;
    lock.unlock();
    auto now = std::chrono::steady_clock::now();
    WebStatus s = ui->backend->Status();
    double dt = std::chrono::duration<double>(now - last).count();
    last = now;
    {
      std::lock_guard tl(ui->traffic_mu);
      ui->traffic.Add(s.rx_bytes, s.tx_bytes, dt);
    }
    lock.lock();
  }
}

}  // namespace

WebUi* WebUiStart(const WebUiConfig& config, WebAuth* auth,
                  WebUiBackend* backend) {
  if (!config.enabled) return nullptr;
  if (std::string err = ProbeBind(config.bind, config.port);
      !err.empty()) {
    spdlog::error("web ui: cannot listen on {}:{}: {}; the UI is "
                  "disabled (set web_ui.port or web_ui.enabled)",
                  config.bind, config.port, err);
    return nullptr;
  }
  auto* ui = new WebUi;
  ui->auth = auth;
  ui->backend = backend;
  ui->config = config;
  ui->tls = !config.tls_cert.empty() && !config.tls_key.empty();

  RegisterAuth(ui);
  RegisterStatus(ui);
  RegisterDerp(ui);
  RegisterWg(ui);
  RegisterStatic(ui);

  // main() owns SIGINT/SIGTERM; see MetricsStart.
  ui->app.signal_clear();
  ui->app.loglevel(crow::LogLevel::Warning);
  ui->app.server_name("hyper-derp");
  if (ui->tls) ui->app.ssl_file(config.tls_cert, config.tls_key);
  ui->app.bindaddr(config.bind).port(config.port).concurrency(2);

  ui->thread = std::thread([ui] {
    try {
      ui->app.run();
    } catch (const std::exception& e) {
      spdlog::error("web ui: server error: {}", e.what());
    }
  });
  if (ui->app.wait_for_server_start(std::chrono::seconds(5)) !=
      std::cv_status::no_timeout) {
    spdlog::error("web ui: could not listen on {}:{} (port in "
                  "use?); the UI is disabled",
                  config.bind, config.port);
    ui->app.stop();
    ui->thread.join();
    delete ui;
    return nullptr;
  }
  ui->sampler = std::thread(SamplerLoop, ui);
  spdlog::info("web ui: {}://{}:{}/", ui->tls ? "https" : "http",
               config.bind, ui->app.port());
  return ui;
}

void WebUiStop(WebUi* ui) {
  if (!ui) return;
  {
    std::lock_guard lock(ui->stop_mu);
    ui->stopping = true;
  }
  ui->stop_cv.notify_all();
  if (ui->sampler.joinable()) ui->sampler.join();
  ui->app.stop();
  if (ui->thread.joinable()) ui->thread.join();
  delete ui;
}

uint16_t WebUiPort(const WebUi* ui) {
  return ui ? const_cast<WebUi*>(ui)->app.port() : 0;
}

}  // namespace hyper_derp
