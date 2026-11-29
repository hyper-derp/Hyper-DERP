/// @file web_ui_backend.cc
/// @brief WebUiBackend implementation over Server.

#include "hyper_derp/web_ui_backend.h"

#include <unistd.h>

#include <chrono>
#include <cstdlib>
#include <mutex>
#include <optional>

#include <spdlog/spdlog.h>

#include "hyper_derp/data_plane.h"
#include "hyper_derp/hd_handshake.h"
#include "hyper_derp/hd_peers.h"
#include "hyper_derp/key_format.h"
#include "hyper_derp/server.h"
#include "hyper_derp/wg_relay.h"

namespace hyper_derp {

namespace {

class ServerBackend : public WebUiBackend {
 public:
  ServerBackend(Server* s, std::string version)
      : s_(s),
        version_(std::move(version)),
        start_(std::chrono::steady_clock::now()) {
    char host[256] = {};
    if (gethostname(host, sizeof(host) - 1) == 0) hostname_ = host;
  }

  WebStatus Status() override {
    WebStatus st;
    st.version = version_;
    st.hostname = hostname_;
    st.uptime_s = static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::seconds>(
            std::chrono::steady_clock::now() - start_)
            .count());
    if (Wg()) {
      st.mode = "wireguard";
      st.port = s_->config.wg.port;
      auto stats = WgRelayGetStats(s_->wg_relay);
      st.wg_xdp_attached = stats.xdp_attached;
      st.wg_rx_packets = stats.rx_packets;
      st.wg_fwd_packets = stats.fwd_packets;
      st.wg_drops = stats.drop_unknown_src + stats.drop_no_link +
                    stats.drop_not_wg_shaped +
                    stats.drop_handshake_pubkey_mismatch +
                    stats.drop_handshake_no_pubkey_match +
                    stats.drop_relearn_unconfirmed;
      st.wg_peer_count = stats.peer_count;
      st.wg_link_count = stats.link_count;
      for (const auto& p : WgRelayListPeers(s_->wg_relay)) {
        st.rx_bytes += p.rx_bytes;
        st.tx_bytes += p.fwd_bytes;
      }
      st.peers_active = static_cast<int64_t>(stats.peer_count);
      return st;
    }
    st.mode = "derp";
    st.port = s_->config.port;
    st.tls = !s_->config.tls_cert.empty() &&
             !s_->config.tls_key.empty();
    const Ctx& dp = s_->data_plane;
    st.workers = dp.num_workers;
    for (int i = 0; i < dp.num_workers; i++) {
      Worker* w = dp.workers[i];
      if (!w) continue;
      st.rx_bytes +=
          __atomic_load_n(&w->stats.recv_bytes, __ATOMIC_RELAXED);
      st.tx_bytes +=
          __atomic_load_n(&w->stats.send_bytes, __ATOMIC_RELAXED);
      for (int j = 0; j < kHtCapacity; j++) {
        if (w->ht[j].occupied == 1) st.peers_active++;
      }
    }
    st.hd_enabled = s_->hd_enabled;
    if (s_->hd_enabled) {
      std::lock_guard lock(s_->hd_peers.mutex);
      st.hd_enroll_mode =
          s_->hd_peers.enroll_mode == HdEnrollMode::kAutoApprove
              ? "auto"
              : "manual";
      for (const auto& p : s_->hd_peers.peers) {
        if (p.occupied == 1 && p.state == HdPeerState::kPending) {
          st.hd_pending++;
        }
      }
    }
    return st;
  }

  std::vector<WebDerpPeer> DerpPeers() override {
    std::vector<WebDerpPeer> out;
    if (Wg()) return out;
    const Ctx& dp = s_->data_plane;
    for (int i = 0; i < dp.num_workers; i++) {
      Worker* w = dp.workers[i];
      if (!w) continue;
      for (int j = 0; j < kHtCapacity; j++) {
        const Peer& p = w->ht[j];
        if (p.occupied != 1) continue;
        char hex[kKeySize * 2 + 1];
        KeyToHex(p.key, hex);
        out.push_back({hex, w->id,
                       p.protocol == PeerProtocol::kHd ? "hd"
                                                       : "derp"});
      }
    }
    return out;
  }

  std::vector<WebHdPeer> HdPeers() override {
    std::vector<WebHdPeer> out;
    if (Wg() || !s_->hd_enabled) return out;
    std::lock_guard lock(s_->hd_peers.mutex);
    for (const auto& p : s_->hd_peers.peers) {
      if (p.occupied != 1) continue;
      const char* state =
          p.state == HdPeerState::kApproved  ? "approved"
          : p.state == HdPeerState::kPending ? "pending"
                                             : "denied";
      out.push_back(
          {KeyToCkString(p.key), state, p.peer_id, p.fd >= 0});
    }
    return out;
  }

  WebOpResult HdApprove(const std::string& key) override {
    Key k{};
    if (auto err = HdKey(key, &k)) return *err;
    int fd = -1;
    uint16_t pid = 0;
    {
      std::lock_guard lock(s_->hd_peers.mutex);
      if (!HdPeersApprove(&s_->hd_peers, k.data())) {
        return NotFound();
      }
      if (auto* p = HdPeersLookup(&s_->hd_peers, k.data())) {
        fd = p->fd;
        pid = p->peer_id;
      }
    }
    if (fd >= 0) {
      HdSendApproved(fd, k);
      DpAddPeer(&s_->data_plane, fd, k, PeerProtocol::kHd, pid);
    }
    return WebOpResult::Ok();
  }

  WebOpResult HdDeny(const std::string& key) override {
    Key k{};
    if (auto err = HdKey(key, &k)) return *err;
    int fd = -1;
    {
      std::lock_guard lock(s_->hd_peers.mutex);
      auto* p = HdPeersLookup(&s_->hd_peers, k.data());
      if (!p) return NotFound();
      fd = p->fd;
      HdPeersDeny(&s_->hd_peers, k.data());
    }
    if (fd >= 0) {
      HdSendDenied(fd, 0, "denied by admin");
      ::close(fd);
    }
    return WebOpResult::Ok();
  }

  WebOpResult HdRevoke(const std::string& key) override {
    Key k{};
    if (auto err = HdKey(key, &k)) return *err;
    int fd = -1;
    {
      std::lock_guard lock(s_->hd_peers.mutex);
      auto* p = HdPeersLookup(&s_->hd_peers, k.data());
      if (!p) return NotFound();
      fd = p->fd;
      HdPeersRevoke(&s_->hd_peers, k.data());
    }
    if (fd >= 0) {
      DpRemovePeer(&s_->data_plane, k);
      ::close(fd);
    }
    return WebOpResult::Ok();
  }

  std::vector<WgRelayPeerInfo> WgPeers() override {
    return Wg() ? WgRelayListPeers(s_->wg_relay)
                : std::vector<WgRelayPeerInfo>{};
  }

  std::vector<WgRelayLinkInfo> WgLinks() override {
    return Wg() ? WgRelayListLinks(s_->wg_relay)
                : std::vector<WgRelayLinkInfo>{};
  }

  std::vector<WgBlocklistView> WgBlocklist() override {
    return Wg() ? WgRelayListBlocklist(s_->wg_relay)
                : std::vector<WgBlocklistView>{};
  }

  WebOpResult WgPeerAdd(const std::string& name,
                        const std::string& endpoint,
                        const std::string& label) override {
    if (!Wg()) return NotWg();
    if (!WgRelayPeerAdd(s_->wg_relay, name, endpoint, label)) {
      return WebOpResult::Fail(
          409, "wg_peer_add_failed",
          "a peer with that name exists, or the endpoint is not "
          "IPv4 host:port");
    }
    return WebOpResult::Ok();
  }

  WebOpResult WgPeerKey(const std::string& name,
                        const std::string& pubkey) override {
    if (!Wg()) return NotWg();
    if (!WgRelayPeerKey(s_->wg_relay, name, pubkey)) {
      return WebOpResult::Fail(
          400, "wg_peer_key_failed",
          "unknown peer, or the key is not a base64 WireGuard "
          "public key");
    }
    return WebOpResult::Ok();
  }

  WebOpResult WgPeerRemove(const std::string& name) override {
    if (!Wg()) return NotWg();
    if (!WgRelayPeerRemove(s_->wg_relay, name)) {
      return WebOpResult::Fail(404, "wg_peer_unknown",
                               "no peer with that name");
    }
    return WebOpResult::Ok();
  }

  WebOpResult WgLinkAdd(const std::string& a,
                        const std::string& b) override {
    if (!Wg()) return NotWg();
    switch (WgRelayLinkAddDetail(s_->wg_relay, a, b)) {
      case kWgLinkOk:
        return WebOpResult::Ok();
      case kWgLinkUnknownPeer:
        return WebOpResult::Fail(404, "wg_peer_unknown",
                                 "both peers must exist");
      case kWgLinkSelfLink:
        return WebOpResult::Fail(400, "wg_link_self",
                                 "a peer can't be linked to itself");
      case kWgLinkLimitExceeded:
        return WebOpResult::Fail(
            409, "link_limit_exceeded",
            "each peer can be in one link; remove its existing "
            "link first");
      case kWgLinkDuplicate:
        return WebOpResult::Fail(409, "wg_link_duplicate",
                                 "these peers are already linked");
    }
    return WebOpResult::Fail(500, "internal", "unexpected result");
  }

  WebOpResult WgLinkRemove(const std::string& a,
                           const std::string& b) override {
    if (!Wg()) return NotWg();
    if (!WgRelayLinkRemove(s_->wg_relay, a, b)) {
      return WebOpResult::Fail(404, "wg_link_unknown",
                               "no such link");
    }
    return WebOpResult::Ok();
  }

  std::string WgPeerConfig(const std::string& name,
                           const std::string& relay_endpoint,
                           const WgRelayConfigHints& hints) override {
    if (!Wg()) return {};
    return WgRelayShowConfig(s_->wg_relay, name, relay_endpoint, hints);
  }

 private:
  bool Wg() const { return s_->wg_relay != nullptr; }

  static WebOpResult NotWg() {
    return WebOpResult::Fail(
        409, "not_in_wg_mode",
        "this relay is not running in wireguard mode");
  }

  static WebOpResult NotFound() {
    return WebOpResult::Fail(404, "not_found", "peer not found");
  }

  std::optional<WebOpResult> HdKey(const std::string& s, Key* k) {
    if (Wg() || !s_->hd_enabled) {
      return WebOpResult::Fail(409, "hd_disabled",
                               "HD enrollment is not enabled");
    }
    if (ParseKeyString(s, k) == KeyPrefix::kInvalid) {
      return WebOpResult::Fail(400, "invalid_key",
                               "key must be ck_<hex> or 64 hex");
    }
    return std::nullopt;
  }

  Server* s_;
  std::string version_;
  std::string hostname_;
  std::chrono::steady_clock::time_point start_;
};

}  // namespace

std::unique_ptr<WebUiBackend> MakeServerWebUiBackend(
    Server* server, std::string version) {
  return std::make_unique<ServerBackend>(server, std::move(version));
}

std::unique_ptr<WebUiRuntime> WebUiLaunch(Server* server,
                                          WebUiConfig config,
                                          std::string version) {
  if (!config.enabled) return nullptr;
  if (config.password_file.empty()) {
    config.password_file = WebDefaultPasswordFile();
  }
  auto rt = std::make_unique<WebUiRuntime>();
  rt->auth = std::make_unique<WebAuth>();
  const char* env = std::getenv("HD_WEB_UI_PASSWORD");
  auto init = WebLoadOrCreatePassword(rt->auth.get(),
                                      config.password_file,
                                      env ? env : "");
  if (!init.error.empty()) spdlog::warn("web ui: {}", init.error);
  if (rt->auth->PasswordHash().empty()) {
    spdlog::error("web ui: no usable password; the UI is disabled");
    return nullptr;
  }
  if (!init.generated.empty()) {
    // Deliberately loud: this is the only place the operator
    // can learn the generated password.
    spdlog::warn("web ui: initial password: {}", init.generated);
    if (init.persisted) {
      spdlog::warn("web ui: change it under Settings; its hash is "
                   "kept in {} (delete the file to generate a new "
                   "one)",
                   config.password_file);
    } else {
      spdlog::warn("web ui: could not save it to {}, so a new one "
                   "is generated on every start; set "
                   "web_ui.password_file or HD_WEB_UI_PASSWORD",
                   config.password_file);
      config.password_file.clear();
    }
  } else if (env && *env) {
    // Changes from the UI can't outlive a restart when the
    // password comes from the environment.
    config.password_file.clear();
  }
  rt->backend = MakeServerWebUiBackend(server, std::move(version));
  rt->ui = WebUiStart(config, rt->auth.get(), rt->backend.get());
  if (!rt->ui) return nullptr;
  if (config.bind != "127.0.0.1" && config.bind != "::1" &&
      config.tls_cert.empty()) {
    spdlog::warn("web ui: listening on {} without TLS; put it "
                 "behind an HTTPS reverse proxy or set "
                 "web_ui.tls_cert/tls_key",
                 config.bind);
  }
  return rt;
}

std::string WebDefaultPasswordFile() {
  // systemd may pass several colon-separated dirs; use the first.
  const char* sd = std::getenv("STATE_DIRECTORY");
  std::string dir = sd && *sd ? sd : "/var/lib/hyper-derp";
  if (auto colon = dir.find(':'); colon != std::string::npos) {
    dir.resize(colon);
  }
  return dir + "/web-ui.passwd";
}

}  // namespace hyper_derp
