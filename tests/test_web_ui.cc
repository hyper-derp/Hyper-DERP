/// @file test_web_ui.cc
/// @brief HTTP-level tests of the web UI against a fake backend.

#include "hyper_derp/web_ui.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <map>
#include <string>
#include <vector>

#include <crow/json.h>
#include <gtest/gtest.h>

namespace hyper_derp {
namespace {

constexpr const char* kPw = "test-password-123";

class FakeBackend : public WebUiBackend {
 public:
  WebStatus Status() override {
    WebStatus s;
    s.mode = wg ? "wireguard" : "derp";
    s.version = "9.9.9";
    s.hostname = "testhost";
    s.port = wg ? 51820 : 3340;
    s.rx_bytes = rx;
    s.tx_bytes = tx;
    s.peers_active = 2;
    s.hd_enabled = true;
    return s;
  }
  std::vector<WebDerpPeer> DerpPeers() override {
    return {{"aa11", 0, "derp"}, {"bb22", 1, "hd"}};
  }
  std::vector<WebHdPeer> HdPeers() override {
    return {{"ck_" + std::string(64, 'a'), "pending", 1, true}};
  }
  WebOpResult HdApprove(const std::string& key) override {
    calls.push_back("approve " + key);
    return WebOpResult::Ok();
  }
  WebOpResult HdDeny(const std::string& key) override {
    calls.push_back("deny " + key);
    return WebOpResult::Ok();
  }
  WebOpResult HdRevoke(const std::string& key) override {
    calls.push_back("revoke " + key);
    return WebOpResult::Fail(404, "not_found", "peer not found");
  }
  std::vector<WgRelayPeerInfo> WgPeers() override {
    std::vector<WgRelayPeerInfo> out;
    for (const auto& [name, ep] : peers) {
      WgRelayPeerInfo p{};
      p.name = name;
      p.endpoint = ep;
      out.push_back(p);
    }
    return out;
  }
  std::vector<WgRelayLinkInfo> WgLinks() override { return links; }
  std::vector<WgBlocklistView> WgBlocklist() override {
    return {{"198.51.100.9", 30, 4}};
  }
  WebOpResult WgPeerAdd(const std::string& name,
                        const std::string& endpoint,
                        const std::string&) override {
    if (peers.count(name)) {
      return WebOpResult::Fail(409, "wg_peer_add_failed", "dup");
    }
    peers[name] = endpoint;
    return WebOpResult::Ok();
  }
  WebOpResult WgPeerKey(const std::string& name,
                        const std::string& key) override {
    if (key == "bad") {
      return WebOpResult::Fail(400, "wg_peer_key_failed", "bad key");
    }
    calls.push_back("key " + name);
    return WebOpResult::Ok();
  }
  WebOpResult WgPeerRemove(const std::string& name) override {
    calls.push_back("remove " + name);
    return peers.erase(name)
               ? WebOpResult::Ok()
               : WebOpResult::Fail(404, "wg_peer_unknown", "unknown");
  }
  WebOpResult WgLinkAdd(const std::string& a,
                        const std::string& b) override {
    links.push_back({a, b});
    return WebOpResult::Ok();
  }
  WebOpResult WgLinkRemove(const std::string& a,
                           const std::string& b) override {
    calls.push_back("unlink " + a + " " + b);
    return WebOpResult::Ok();
  }
  std::string WgPeerConfig(const std::string& name,
                           const std::string& ep,
                           const WgRelayConfigHints& hints) override {
    if (!peers.count(name)) return {};
    return "Address = " + hints.address + "\n[Peer]\nAllowedIPs = " +
           hints.allowed_ips + "\nEndpoint = " + ep + "\n";
  }

  bool wg = false;
  uint64_t rx = 0;
  uint64_t tx = 0;
  std::map<std::string, std::string> peers;
  std::vector<WgRelayLinkInfo> links;
  std::vector<std::string> calls;
};

struct Resp {
  int status = 0;
  std::map<std::string, std::string> headers;
  std::string body;
};

/// Minimal HTTP/1.1 client: one request per connection.
Resp Request(uint16_t port, const std::string& method,
             const std::string& path, const std::string& body = "",
             const std::vector<std::string>& headers = {}) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  Resp r;
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr))) {
    close(fd);
    return r;
  }
  std::string req = method + " " + path + " HTTP/1.1\r\n" +
                    "Host: 127.0.0.1\r\nConnection: close\r\n";
  for (const auto& h : headers) req += h + "\r\n";
  if (!body.empty()) {
    req += "Content-Type: application/json\r\n";
  }
  req += "Content-Length: " + std::to_string(body.size()) +
         "\r\n\r\n" + body;
  (void)!write(fd, req.data(), req.size());
  std::string raw;
  char buf[4096];
  ssize_t n;
  while ((n = read(fd, buf, sizeof(buf))) > 0) raw.append(buf, n);
  close(fd);
  auto hdr_end = raw.find("\r\n\r\n");
  if (hdr_end == std::string::npos) return r;
  r.body = raw.substr(hdr_end + 4);
  std::string head = raw.substr(0, hdr_end);
  r.status = std::stoi(head.substr(9, 3));
  size_t pos = head.find("\r\n");
  while (pos != std::string::npos && pos < head.size()) {
    size_t next = head.find("\r\n", pos + 2);
    std::string line = head.substr(
        pos + 2, (next == std::string::npos ? head.size() : next) -
                     pos - 2);
    auto colon = line.find(':');
    if (colon != std::string::npos) {
      std::string k = line.substr(0, colon);
      for (auto& c : k) c = static_cast<char>(std::tolower(c));
      r.headers[k] = line.substr(colon + 2);
    }
    pos = next;
  }
  return r;
}

class WebUiTest : public ::testing::Test {
 protected:
  void SetUp() override {
    ASSERT_TRUE(auth_.SetPassword(kPw));
    WebUiConfig cfg;
    cfg.port = 0;
    cfg.public_host = "relay.example.com";
    ui_ = WebUiStart(cfg, &auth_, &backend_);
    ASSERT_NE(ui_, nullptr);
    port_ = WebUiPort(ui_);
    ASSERT_NE(port_, 0);
  }
  void TearDown() override { WebUiStop(ui_); }

  /// Logs in; fills cookie_ and csrf_.
  void Login() {
    auto r = Request(port_, "POST", "/api/login",
                     std::string("{\"password\":\"") + kPw + "\"}");
    ASSERT_EQ(r.status, 200) << r.body;
    std::string sc = r.headers["set-cookie"];
    ASSERT_NE(sc.find("HttpOnly"), std::string::npos);
    ASSERT_NE(sc.find("SameSite=Strict"), std::string::npos);
    cookie_ = "Cookie: " + sc.substr(0, sc.find(';'));
    auto j = crow::json::load(r.body);
    csrf_ = std::string(j["csrf"].s());
  }

  Resp Get(const std::string& path) {
    return Request(port_, "GET", path, "", {cookie_});
  }
  Resp Mutate(const std::string& method, const std::string& path,
              const std::string& body = "") {
    return Request(port_, method, path, body,
                   {cookie_, "X-CSRF-Token: " + csrf_});
  }

  WebAuth auth_;
  FakeBackend backend_;
  WebUi* ui_ = nullptr;
  uint16_t port_ = 0;
  std::string cookie_;
  std::string csrf_;
};

TEST_F(WebUiTest, ServesIndexWithSecurityHeaders) {
  auto r = Request(port_, "GET", "/");
  EXPECT_EQ(r.status, 200);
  EXPECT_NE(r.body.find("<title>Hyper-DERP</title>"), std::string::npos);
  EXPECT_NE(r.headers["content-security-policy"].find(
                "script-src 'self'"),
            std::string::npos);
  EXPECT_EQ(r.headers["x-content-type-options"], "nosniff");
  EXPECT_EQ(r.headers["x-frame-options"], "DENY");
}

TEST_F(WebUiTest, ServesAssetsWithTypes) {
  auto js = Request(port_, "GET", "/app.js");
  EXPECT_EQ(js.status, 200);
  EXPECT_NE(js.headers["content-type"].find("javascript"),
            std::string::npos);
  EXPECT_NE(js.body.find("'use strict'"), std::string::npos);
  EXPECT_EQ(Request(port_, "GET", "/style.css").status, 200);
  EXPECT_EQ(Request(port_, "GET", "/favicon.svg").status, 200);
  auto logo = Request(port_, "GET", "/logo.svg");
  EXPECT_EQ(logo.status, 200);
  EXPECT_EQ(logo.headers["content-type"], "image/svg+xml");
  EXPECT_EQ(Request(port_, "GET", "/nope.js").status, 404);
  EXPECT_EQ(Request(port_, "GET", "/../etc/passwd").status, 404);
}

TEST_F(WebUiTest, ApiNeedsLogin) {
  for (const char* p : {"/api/status", "/api/traffic", "/api/derp/peers",
                        "/api/hd/peers", "/api/wg/peers"}) {
    EXPECT_EQ(Request(port_, "GET", p).status, 401) << p;
  }
  auto s = Request(port_, "GET", "/api/session");
  EXPECT_EQ(s.status, 200);
  EXPECT_NE(s.body.find("\"authenticated\":false"), std::string::npos);
}

TEST_F(WebUiTest, WrongPasswordRejected) {
  auto r = Request(port_, "POST", "/api/login",
                   "{\"password\":\"wrong-password\"}");
  EXPECT_EQ(r.status, 401);
  EXPECT_EQ(r.headers.count("set-cookie"), 0u);
  EXPECT_EQ(Request(port_, "POST", "/api/login", "not json").status, 401);
}

TEST_F(WebUiTest, RepeatedFailuresLockOut) {
  int last = 0;
  for (int i = 0; i < kWebMaxFailures; i++) {
    last = Request(port_, "POST", "/api/login",
                   "{\"password\":\"wrong-password\"}")
               .status;
  }
  EXPECT_EQ(last, 429);
}

TEST_F(WebUiTest, SessionAndStatus) {
  Login();
  auto s = Get("/api/session");
  EXPECT_NE(s.body.find("\"authenticated\":true"), std::string::npos);
  EXPECT_NE(s.body.find(csrf_), std::string::npos);
  auto st = Get("/api/status");
  ASSERT_EQ(st.status, 200);
  auto j = crow::json::load(st.body);
  EXPECT_EQ(std::string(j["mode"].s()), "derp");
  EXPECT_EQ(std::string(j["version"].s()), "9.9.9");
  EXPECT_EQ(std::string(j["public_host"].s()), "relay.example.com");
  EXPECT_EQ(st.headers["cache-control"], "no-store");
}

TEST_F(WebUiTest, MutationsNeedCsrf) {
  Login();
  std::string key = "ck_" + std::string(64, 'a');
  auto no_csrf = Request(port_, "POST", "/api/hd/peers/" + key + "/approve",
                         "", {cookie_});
  EXPECT_EQ(no_csrf.status, 403);
  auto bad_csrf = Request(port_, "POST",
                          "/api/hd/peers/" + key + "/approve", "",
                          {cookie_, "X-CSRF-Token: nope"});
  EXPECT_EQ(bad_csrf.status, 403);
  EXPECT_TRUE(backend_.calls.empty());
  auto ok = Mutate("POST", "/api/hd/peers/" + key + "/approve");
  EXPECT_EQ(ok.status, 200);
  ASSERT_EQ(backend_.calls.size(), 1u);
  EXPECT_EQ(backend_.calls[0], "approve " + key);
}

TEST_F(WebUiTest, BackendErrorsMapToStatus) {
  Login();
  auto r = Mutate("DELETE", "/api/hd/peers/ck_x");
  EXPECT_EQ(r.status, 404);
  EXPECT_NE(r.body.find("\"error\":\"not_found\""), std::string::npos);
}

TEST_F(WebUiTest, DerpAndHdLists) {
  Login();
  auto d = crow::json::load(Get("/api/derp/peers").body);
  ASSERT_EQ(d["peers"].size(), 2u);
  EXPECT_EQ(std::string(d["peers"][1]["protocol"].s()), "hd");
  auto h = crow::json::load(Get("/api/hd/peers").body);
  ASSERT_EQ(h["peers"].size(), 1u);
  EXPECT_EQ(std::string(h["peers"][0]["state"].s()), "pending");
}

TEST_F(WebUiTest, WireguardPeerLifecycle) {
  backend_.wg = true;
  Login();
  EXPECT_EQ(Mutate("POST", "/api/wg/peers", "{\"name\":\"alice\"}").status,
            400);
  EXPECT_EQ(Mutate("POST", "/api/wg/peers",
                   R"({"name":"alice","endpoint":"1.2.3.4:51820"})")
                .status,
            200);
  EXPECT_EQ(Mutate("POST", "/api/wg/peers",
                   R"({"name":"alice","endpoint":"1.2.3.4:51820"})")
                .status,
            409);
  // A bad pubkey rolls the add back.
  EXPECT_EQ(Mutate("POST", "/api/wg/peers",
                   R"({"name":"bob","endpoint":"5.6.7.8:51820",)"
                   R"("pubkey":"bad"})")
                .status,
            400);
  EXPECT_EQ(backend_.peers.count("bob"), 0u);
  EXPECT_EQ(Mutate("POST", "/api/wg/peers",
                   R"({"name":"bob","endpoint":"5.6.7.8:51820",)"
                   R"("pubkey":"good"})")
                .status,
            200);
  EXPECT_EQ(Mutate("POST", "/api/wg/links", R"({"a":"alice","b":"bob"})")
                .status,
            200);
  auto peers = crow::json::load(Get("/api/wg/peers").body);
  EXPECT_EQ(peers["peers"].size(), 2u);
  auto links = crow::json::load(Get("/api/wg/links").body);
  ASSERT_EQ(links["links"].size(), 1u);
  auto cfg = Get("/api/wg/peers/alice/config?endpoint=r.example:51820"
                 "&address=10.99.0.1%2F24&allowed_ips=10.99.0.2%2F32");
  ASSERT_EQ(cfg.status, 200);
  EXPECT_NE(cfg.body.find("r.example:51820"), std::string::npos);
  EXPECT_NE(cfg.body.find("10.99.0.1/24"), std::string::npos);
  EXPECT_NE(cfg.body.find("10.99.0.2/32"), std::string::npos);
  EXPECT_EQ(Get("/api/wg/peers/zed/config").status, 404);
  EXPECT_EQ(Mutate("DELETE", "/api/wg/links?a=alice&b=bob").status, 200);
  EXPECT_EQ(Mutate("DELETE", "/api/wg/links?a=alice").status, 400);
  EXPECT_EQ(Mutate("DELETE", "/api/wg/peers/alice").status, 200);
  EXPECT_EQ(Mutate("DELETE", "/api/wg/peers/alice").status, 404);
  auto bl = crow::json::load(Get("/api/wg/blocklist").body);
  EXPECT_EQ(bl["blocked"].size(), 1u);
}

TEST_F(WebUiTest, LogoutEndsSession) {
  Login();
  EXPECT_EQ(Mutate("POST", "/api/logout").status, 200);
  EXPECT_EQ(Get("/api/status").status, 401);
}

TEST_F(WebUiTest, ChangePassword) {
  Login();
  EXPECT_EQ(Mutate("POST", "/api/password",
                   R"({"current":"wrong-one-xx","new":"another-pass-1"})")
                .status,
            403);
  EXPECT_EQ(Mutate("POST", "/api/password",
                   std::string(R"({"current":")") + kPw +
                       R"(","new":"short"})")
                .status,
            400);
  auto ok = Mutate("POST", "/api/password",
                   std::string(R"({"current":")") + kPw +
                       R"(","new":"another-pass-1"})");
  EXPECT_EQ(ok.status, 200);
  // No password_file configured, so it is not persisted.
  EXPECT_NE(ok.body.find("\"persisted\":false"), std::string::npos);
  EXPECT_EQ(Request(port_, "POST", "/api/login",
                    R"({"password":"another-pass-1"})")
                .status,
            200);
}

TEST(WebUiStartTest, DisabledReturnsNull) {
  WebAuth auth;
  FakeBackend backend;
  WebUiConfig cfg;
  cfg.enabled = false;
  EXPECT_EQ(WebUiStart(cfg, &auth, &backend), nullptr);
  WebUiStop(nullptr);
}

TEST(WebUiStartTest, PortInUseReturnsNull) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)),
            0);
  ASSERT_EQ(listen(fd, 1), 0);
  socklen_t len = sizeof(addr);
  getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  WebAuth auth;
  FakeBackend backend;
  WebUiConfig cfg;
  cfg.port = ntohs(addr.sin_port);
  EXPECT_EQ(WebUiStart(cfg, &auth, &backend), nullptr);
  close(fd);
}

TEST(WebTrafficRingTest, RatesAndWrap) {
  WebTrafficRing ring;
  ring.Add(1000, 2000, 1.0);
  EXPECT_TRUE(ring.Snapshot().empty());
  ring.Add(1125, 2250, 1.0);
  auto s = ring.Snapshot();
  ASSERT_EQ(s.size(), 1u);
  EXPECT_EQ(s[0].rx_bps, 1000u);
  EXPECT_EQ(s[0].tx_bps, 2000u);
  // A counter reset gives a zero sample, not a huge one.
  ring.Add(10, 10, 1.0);
  EXPECT_EQ(ring.Snapshot().back().rx_bps, 0u);
  for (int i = 0; i < WebTrafficRing::kSlots + 10; i++) {
    ring.Add(10 + (i + 1) * 100, 10, 1.0);
  }
  s = ring.Snapshot();
  EXPECT_EQ(s.size(), static_cast<size_t>(WebTrafficRing::kSlots));
  EXPECT_EQ(s.back().rx_bps, 800u);
}

}  // namespace
}  // namespace hyper_derp
