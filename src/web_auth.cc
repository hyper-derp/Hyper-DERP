/// @file web_auth.cc
/// @brief Web UI password, session and CSRF handling.

#include "hyper_derp/web_auth.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstring>
#include <fstream>
#include <sstream>

#include <sodium.h>

namespace hyper_derp {

namespace {

uint64_t SteadySeconds() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::seconds>(
          std::chrono::steady_clock::now().time_since_epoch())
          .count());
}

bool ConstantTimeEqual(const std::string& a,
                       const std::string& b) {
  if (a.size() != b.size()) return false;
  return sodium_memcmp(a.data(), b.data(), a.size()) == 0;
}

}  // namespace

WebAuth::WebAuth(Clock clock)
    : clock_(clock ? std::move(clock) : Clock(SteadySeconds)) {
  // sodium_init is idempotent and thread-safe; a failure here
  // means the CSPRNG is unusable, which randombytes_* would
  // abort on anyway.
  (void)sodium_init();
}

bool WebAuth::SetPassword(const std::string& password) {
  if (password.size() < kWebMinPasswordLen) return false;
  std::array<char, crypto_pwhash_STRBYTES> out{};
  if (crypto_pwhash_str(out.data(), password.data(), password.size(),
                        crypto_pwhash_OPSLIMIT_INTERACTIVE,
                        crypto_pwhash_MEMLIMIT_INTERACTIVE) !=
      0) {
    return false;
  }
  std::lock_guard lock(mu_);
  hash_ = out.data();
  return true;
}

bool WebAuth::SetPasswordHash(const std::string& hash) {
  // crypto_pwhash_str_needs_rehash returns -1 for strings it
  // cannot parse, which is the validity check we want.
  if (hash.empty() || hash.size() >= crypto_pwhash_STRBYTES ||
      crypto_pwhash_str_needs_rehash(
          hash.c_str(), crypto_pwhash_OPSLIMIT_INTERACTIVE,
          crypto_pwhash_MEMLIMIT_INTERACTIVE) == -1) {
    return false;
  }
  std::lock_guard lock(mu_);
  hash_ = hash;
  return true;
}

std::string WebAuth::PasswordHash() const {
  std::lock_guard lock(mu_);
  return hash_;
}

bool WebAuth::VerifyLocked(const std::string& password) const {
  if (hash_.empty()) return false;
  return crypto_pwhash_str_verify(hash_.c_str(), password.data(),
                                  password.size()) == 0;
}

void WebAuth::PruneLocked(uint64_t now) {
  for (auto it = sessions_.begin(); it != sessions_.end();) {
    if (it->second.expires_at <= now) {
      it = sessions_.erase(it);
    } else {
      ++it;
    }
  }
  for (auto it = failures_.begin(); it != failures_.end();) {
    if (now - it->second.window_start >= kWebFailureWindowSec) {
      it = failures_.erase(it);
    } else {
      ++it;
    }
  }
}

WebLoginResult WebAuth::Login(const std::string& addr,
                              const std::string& password,
                              std::string* token) {
  uint64_t now = clock_();
  std::string hash;
  {
    std::lock_guard lock(mu_);
    PruneLocked(now);
    auto it = failures_.find(addr);
    if (it != failures_.end() &&
        it->second.count >= kWebMaxFailures) {
      return WebLoginResult::kLockedOut;
    }
    hash = hash_;
  }
  // Argon2 verification takes tens of milliseconds and 64 MiB;
  // do it outside the lock so one slow login does not block
  // every other request's session check.
  bool ok = !hash.empty() &&
            crypto_pwhash_str_verify(hash.c_str(), password.data(),
                                     password.size()) == 0;
  std::lock_guard lock(mu_);
  if (!ok) {
    auto& f = failures_[addr];
    if (f.count == 0) f.window_start = now;
    f.count++;
    return f.count >= kWebMaxFailures ? WebLoginResult::kLockedOut
                                      : WebLoginResult::kBadPassword;
  }
  failures_.erase(addr);
  std::string tok = WebRandomToken();
  sessions_[tok] = WebSession{WebRandomToken(16),
                              now + kWebSessionTtlSec};
  *token = std::move(tok);
  return WebLoginResult::kOk;
}

void WebAuth::Logout(const std::string& token) {
  std::lock_guard lock(mu_);
  sessions_.erase(token);
}

std::optional<WebSession> WebAuth::Session(
    const std::string& token) {
  if (token.empty()) return std::nullopt;
  uint64_t now = clock_();
  std::lock_guard lock(mu_);
  auto it = sessions_.find(token);
  if (it == sessions_.end()) return std::nullopt;
  if (it->second.expires_at <= now) {
    sessions_.erase(it);
    return std::nullopt;
  }
  return it->second;
}

bool WebAuth::CheckCsrf(const std::string& token,
                        const std::string& csrf) {
  auto s = Session(token);
  return s && !csrf.empty() && ConstantTimeEqual(s->csrf, csrf);
}

bool WebAuth::ChangePassword(const std::string& current,
                             const std::string& next,
                             const std::string& keep_token) {
  if (next.size() < kWebMinPasswordLen) return false;
  {
    std::lock_guard lock(mu_);
    if (!VerifyLocked(current)) return false;
  }
  if (!SetPassword(next)) return false;
  std::lock_guard lock(mu_);
  for (auto it = sessions_.begin(); it != sessions_.end();) {
    if (it->first != keep_token) {
      it = sessions_.erase(it);
    } else {
      ++it;
    }
  }
  return true;
}

size_t WebAuth::SessionCount() {
  std::lock_guard lock(mu_);
  PruneLocked(clock_());
  return sessions_.size();
}

std::string WebRandomToken(size_t bytes) {
  (void)sodium_init();
  std::string raw(bytes, '\0');
  randombytes_buf(raw.data(), raw.size());
  std::string hex(bytes * 2 + 1, '\0');
  sodium_bin2hex(hex.data(), hex.size(),
                 reinterpret_cast<const unsigned char*>(raw.data()),
                 raw.size());
  hex.pop_back();
  return hex;
}

std::string WebGeneratePassword() {
  (void)sodium_init();
  // No 0/o, 1/l/i: the password is read off a log line and
  // typed by hand.
  static constexpr char kAlphabet[] =
      "abcdefghjkmnpqrstuvwxyz23456789";
  constexpr uint32_t kN = sizeof(kAlphabet) - 1;
  std::string out;
  for (int i = 0; i < 16; i++) {
    if (i > 0 && i % 4 == 0) out += '-';
    out += kAlphabet[randombytes_uniform(kN)];
  }
  return out;
}

bool WebSavePasswordHash(const std::string& path,
                         const std::string& hash) {
  std::string tmp = path + ".tmp";
  int fd = ::open(tmp.c_str(),
                  O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  std::string line = hash + "\n";
  bool ok = ::write(fd, line.data(), line.size()) ==
                static_cast<ssize_t>(line.size()) &&
            ::fsync(fd) == 0;
  ::close(fd);
  if (!ok || ::rename(tmp.c_str(), path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    return false;
  }
  return true;
}

WebPasswordInit WebLoadOrCreatePassword(
    WebAuth* auth, const std::string& path,
    const std::string& env_password) {
  WebPasswordInit res;
  if (!env_password.empty()) {
    if (!auth->SetPassword(env_password)) {
      res.error = "HD_WEB_UI_PASSWORD is shorter than " +
                  std::to_string(kWebMinPasswordLen) +
                  " characters";
    }
    return res;
  }
  if (!path.empty()) {
    std::ifstream in(path);
    if (in) {
      std::string hash;
      std::getline(in, hash);
      if (auth->SetPasswordHash(hash)) {
        res.persisted = true;
        return res;
      }
      res.error = "ignoring unreadable password file " + path;
    }
  }
  res.generated = WebGeneratePassword();
  if (!auth->SetPassword(res.generated)) {
    res.error = "failed to hash generated password";
    res.generated.clear();
    return res;
  }
  if (!path.empty()) {
    res.persisted = WebSavePasswordHash(path, auth->PasswordHash());
  }
  return res;
}

}  // namespace hyper_derp
