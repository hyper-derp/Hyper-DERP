/// @file web_auth.h
/// @brief Authentication state for the web UI: password hash,
///   login sessions, CSRF tokens and login rate limiting.
///
/// Pure logic with an injectable clock and no I/O except the
/// optional password-hash file, so it is unit-testable without
/// an HTTP server.

#ifndef INCLUDE_HYPER_DERP_WEB_AUTH_H_
#define INCLUDE_HYPER_DERP_WEB_AUTH_H_

#include <cstdint>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>

namespace hyper_derp {

/// Minimum accepted length for a web UI password.
inline constexpr size_t kWebMinPasswordLen = 10;

/// Failed logins from one address before it is locked out.
inline constexpr int kWebMaxFailures = 5;

/// Window in which failures count, and the lockout length.
inline constexpr uint64_t kWebFailureWindowSec = 300;

/// Session lifetime from login. Not sliding: the operator logs
/// in again after this.
inline constexpr uint64_t kWebSessionTtlSec = 12 * 3600;

/// A logged-in browser session.
struct WebSession {
  std::string csrf;
  uint64_t expires_at = 0;
};

/// Outcome of WebAuth::Login.
enum class WebLoginResult {
  kOk,
  kBadPassword,
  kLockedOut,
};

/// Password + session store. Thread-safe.
class WebAuth {
 public:
  /// Clock returning seconds since an arbitrary epoch.
  using Clock = std::function<uint64_t()>;

  /// @param clock Time source; defaults to steady_clock.
  explicit WebAuth(Clock clock = {});

  /// Hashes `password` with Argon2id and stores the hash.
  /// @returns false if the password is too short or hashing
  ///   failed (out of memory).
  bool SetPassword(const std::string& password);

  /// Installs an existing libsodium `crypto_pwhash_str` hash.
  /// @returns false if `hash` is not a recognised hash string.
  bool SetPasswordHash(const std::string& hash);

  /// The stored hash, empty if none is set.
  std::string PasswordHash() const;

  /// Checks `password` from `addr`. On success creates a
  /// session and writes its token to `*token`.
  WebLoginResult Login(const std::string& addr,
                       const std::string& password,
                       std::string* token);

  /// Ends the session, if any.
  void Logout(const std::string& token);

  /// Looks up a live session. Expired sessions are dropped.
  std::optional<WebSession> Session(const std::string& token);

  /// True if `token` names a live session whose CSRF token is
  /// `csrf`. Compared in constant time.
  bool CheckCsrf(const std::string& token,
                 const std::string& csrf);

  /// Verifies `current`, then replaces the password and ends
  /// every session except `keep_token`.
  /// @returns false if `current` is wrong or `next` is too
  ///   short.
  bool ChangePassword(const std::string& current,
                      const std::string& next,
                      const std::string& keep_token);

  /// Number of live sessions (for tests and the status page).
  size_t SessionCount();

 private:
  struct Failures {
    int count = 0;
    uint64_t window_start = 0;
  };

  bool VerifyLocked(const std::string& password) const;
  void PruneLocked(uint64_t now);

  Clock clock_;
  mutable std::mutex mu_;
  std::string hash_;
  std::unordered_map<std::string, WebSession> sessions_;
  std::unordered_map<std::string, Failures> failures_;
};

/// Random URL-safe token of `bytes` random bytes, hex-encoded.
std::string WebRandomToken(size_t bytes = 32);

/// Random human-typeable password (lowercase letters and
/// digits, no look-alikes), grouped as xxxx-xxxx-xxxx-xxxx.
std::string WebGeneratePassword();

/// Result of WebLoadOrCreatePassword.
struct WebPasswordInit {
  /// Set when a password was generated and must be shown to
  /// the operator once.
  std::string generated;
  /// True if the hash is persisted at `path`.
  bool persisted = false;
  /// Human-readable problem, empty on success.
  std::string error;
};

/// Initialises `auth`'s password, in priority order:
///   1. `env_password` if non-empty (not persisted);
///   2. the hash stored in `path`, if the file exists;
///   3. a newly generated password, whose hash is written to
///      `path` (mode 0600). If `path` is empty or unwritable
///      the password lives in memory only.
WebPasswordInit WebLoadOrCreatePassword(
    WebAuth* auth, const std::string& path,
    const std::string& env_password);

/// Atomically writes `hash` to `path` with mode 0600.
bool WebSavePasswordHash(const std::string& path,
                         const std::string& hash);

}  // namespace hyper_derp

#endif  // INCLUDE_HYPER_DERP_WEB_AUTH_H_
