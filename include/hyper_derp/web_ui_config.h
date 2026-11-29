/// @file web_ui_config.h
/// @brief `web_ui:` config block. Separate from web_ui.h so
///   server.h can embed it without pulling in the UI (and,
///   through it, wg_relay.h, which includes server.h).

#ifndef INCLUDE_HYPER_DERP_WEB_UI_CONFIG_H_
#define INCLUDE_HYPER_DERP_WEB_UI_CONFIG_H_

#include <cstdint>
#include <string>

namespace hyper_derp {

/// `web_ui:` config block.
struct WebUiConfig {
  /// Serve the UI. On by default; it binds to loopback.
  bool enabled = true;
  /// Listen address. 127.0.0.1 keeps it local; reach it via
  /// an SSH tunnel or a reverse proxy, or bind 0.0.0.0 (it is
  /// password-protected) preferably together with TLS.
  std::string bind = "127.0.0.1";
  uint16_t port = 8080;
  /// Where the Argon2id password hash is kept. Empty: use
  /// $STATE_DIRECTORY/web-ui.passwd or
  /// /var/lib/hyper-derp/web-ui.passwd.
  std::string password_file;
  /// Optional HTTPS for the UI itself.
  std::string tls_cert;
  std::string tls_key;
  /// Hostname clients use to reach the relay; pre-fills the
  /// endpoint in generated WireGuard configs. Empty: the UI
  /// uses the hostname from the browser's address bar.
  std::string public_host;
};

}  // namespace hyper_derp

#endif  // INCLUDE_HYPER_DERP_WEB_UI_CONFIG_H_
