/// @file web_ui.h
/// @brief Browser-based admin UI: embedded single-page app plus
///   a session-authenticated JSON API.
///
/// The HTTP layer talks to the daemon only through
/// WebUiBackend, so it runs (and is tested) the same way in
/// DERP, HD and wireguard modes, or against a fake.

#ifndef INCLUDE_HYPER_DERP_WEB_UI_H_
#define INCLUDE_HYPER_DERP_WEB_UI_H_

#include <cstdint>
#include <string>
#include <vector>

#include "hyper_derp/web_auth.h"
#include "hyper_derp/web_ui_config.h"
#include "hyper_derp/wg_relay.h"

namespace hyper_derp {

/// Snapshot for the overview page.
struct WebStatus {
  /// "derp" or "wireguard".
  std::string mode;
  std::string version;
  std::string hostname;
  uint64_t uptime_s = 0;
  /// DERP TCP port, or the wireguard UDP port.
  uint16_t port = 0;
  bool tls = false;
  int workers = 0;
  int64_t peers_active = 0;
  /// Cumulative bytes received/sent by the relay.
  uint64_t rx_bytes = 0;
  uint64_t tx_bytes = 0;
  bool hd_enabled = false;
  std::string hd_enroll_mode;
  int hd_pending = 0;
  /// Wireguard mode only.
  bool wg_xdp_attached = false;
  uint64_t wg_rx_packets = 0;
  uint64_t wg_fwd_packets = 0;
  uint64_t wg_drops = 0;
  size_t wg_peer_count = 0;
  size_t wg_link_count = 0;
};

/// A client connected to the DERP data plane.
struct WebDerpPeer {
  /// Public key, hex.
  std::string key;
  int worker = 0;
  /// "derp" or "hd".
  std::string protocol;
};

/// An HD client known to the enrollment registry.
struct WebHdPeer {
  /// Public key, ck_<hex>.
  std::string key;
  /// "pending", "approved" or "denied".
  std::string state;
  int peer_id = 0;
  bool connected = false;
};

/// Result of a mutating backend call.
struct WebOpResult {
  bool ok = true;
  /// HTTP status to answer with when !ok.
  int status = 200;
  /// Stable machine-readable code, e.g. "wg_peer_unknown".
  std::string code;
  /// Message shown to the operator.
  std::string message;

  static WebOpResult Ok() { return {}; }
  static WebOpResult Fail(int status, std::string code,
                          std::string message) {
    return {false, status, std::move(code), std::move(message)};
  }
};

/// Everything the web UI needs from the daemon.
class WebUiBackend {
 public:
  virtual ~WebUiBackend() = default;

  virtual WebStatus Status() = 0;

  // DERP / HD.
  virtual std::vector<WebDerpPeer> DerpPeers() = 0;
  virtual std::vector<WebHdPeer> HdPeers() = 0;
  virtual WebOpResult HdApprove(const std::string& key) = 0;
  virtual WebOpResult HdDeny(const std::string& key) = 0;
  virtual WebOpResult HdRevoke(const std::string& key) = 0;

  // Wireguard relay.
  virtual std::vector<WgRelayPeerInfo> WgPeers() = 0;
  virtual std::vector<WgRelayLinkInfo> WgLinks() = 0;
  virtual std::vector<WgBlocklistView> WgBlocklist() = 0;
  virtual WebOpResult WgPeerAdd(const std::string& name,
                                const std::string& endpoint,
                                const std::string& label) = 0;
  virtual WebOpResult WgPeerKey(const std::string& name,
                                const std::string& pubkey) = 0;
  virtual WebOpResult WgPeerRemove(const std::string& name) = 0;
  virtual WebOpResult WgLinkAdd(const std::string& a,
                                const std::string& b) = 0;
  virtual WebOpResult WgLinkRemove(const std::string& a,
                                   const std::string& b) = 0;
  /// wg-quick config for `name`, empty if unknown.
  virtual std::string WgPeerConfig(
      const std::string& name, const std::string& relay_endpoint,
      const WgRelayConfigHints& hints) = 0;
};

struct WebUi;

/// Starts the UI server on a background thread.
/// @param config Listen/TLS settings.
/// @param auth Password + sessions; must outlive the server.
/// @param backend Daemon access; must outlive the server.
/// @returns nullptr if disabled or the port can't be bound.
WebUi* WebUiStart(const WebUiConfig& config, WebAuth* auth,
                  WebUiBackend* backend);

/// Stops the server and frees it. Null is a no-op.
void WebUiStop(WebUi* ui);

/// Port actually bound (useful when config.port was 0).
uint16_t WebUiPort(const WebUi* ui);

/// Per-second traffic history for the overview chart. Kept
/// separate from the HTTP layer so it can be tested alone.
class WebTrafficRing {
 public:
  static constexpr int kSlots = 300;

  struct Sample {
    uint64_t rx_bps = 0;
    uint64_t tx_bps = 0;
  };

  /// Feeds cumulative byte counters observed `dt_s` seconds
  /// after the previous call. Counter resets (a smaller value
  /// than last time) produce a zero sample.
  void Add(uint64_t rx_bytes, uint64_t tx_bytes, double dt_s);

  /// Oldest first, at most kSlots.
  std::vector<Sample> Snapshot() const;

 private:
  Sample slots_[kSlots];
  int head_ = 0;
  int count_ = 0;
  bool primed_ = false;
  uint64_t last_rx_ = 0;
  uint64_t last_tx_ = 0;
};

}  // namespace hyper_derp

#endif  // INCLUDE_HYPER_DERP_WEB_UI_H_
