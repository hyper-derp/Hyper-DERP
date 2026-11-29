/// @file web_ui_backend.h
/// @brief WebUiBackend over a running Server (any mode).

#ifndef INCLUDE_HYPER_DERP_WEB_UI_BACKEND_H_
#define INCLUDE_HYPER_DERP_WEB_UI_BACKEND_H_

#include <memory>
#include <string>

#include "hyper_derp/web_ui.h"

namespace hyper_derp {

struct Server;

/// @param server Running server; in wireguard mode only
///   `config` and `wg_relay` are used.
/// @param version Shown on the overview page.
std::unique_ptr<WebUiBackend> MakeServerWebUiBackend(
    Server* server, std::string version);

/// Everything a running web UI owns. Destroying it stops the
/// server before the backend and auth state go away.
struct WebUiRuntime {
  std::unique_ptr<WebAuth> auth;
  std::unique_ptr<WebUiBackend> backend;
  WebUi* ui = nullptr;
  ~WebUiRuntime() { WebUiStop(ui); }
};

/// Sets up the password (HD_WEB_UI_PASSWORD, the password file,
/// or a generated one that is logged once), then starts the UI.
/// @returns nullptr if the UI is disabled or failed to start;
///   failures are logged and never fatal to the relay.
std::unique_ptr<WebUiRuntime> WebUiLaunch(Server* server,
                                          WebUiConfig config,
                                          std::string version);

/// Default password-file location: $STATE_DIRECTORY (set by
/// systemd's StateDirectory=) or /var/lib/hyper-derp.
std::string WebDefaultPasswordFile();

}  // namespace hyper_derp

#endif  // INCLUDE_HYPER_DERP_WEB_UI_BACKEND_H_
