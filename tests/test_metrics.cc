/// @file test_metrics.cc
/// @brief Unit tests for the metrics HTTP server lifecycle.

#include "hyper_derp/metrics.h"

#include <arpa/inet.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
#include <memory>
#include <string>
#include <thread>

#include <gtest/gtest.h>

namespace hyper_derp {
namespace {

std::atomic<int> g_signal_count{0};

void CountingHandler(int /*sig*/) {
  g_signal_count.fetch_add(1, std::memory_order_relaxed);
}

/// Returns a TCP port that was free a moment ago.
uint16_t PickFreePort() {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr));
  socklen_t len = sizeof(addr);
  getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  close(fd);
  return ntohs(addr.sin_port);
}

/// Polls until something accepts TCP on 127.0.0.1:port.
bool WaitForListen(uint16_t port) {
  auto deadline = std::chrono::steady_clock::now() +
                  std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(port);
    int rc = connect(fd, reinterpret_cast<sockaddr*>(&addr),
                     sizeof(addr));
    close(fd);
    if (rc == 0) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

// Regression: Crow's default signal handling used to replace
// the daemon's SIGTERM handler, so `docker stop` / `systemctl
// stop` only stopped the metrics server and the relay hung
// until SIGKILL.
TEST(MetricsTest, DoesNotStealStopSignals) {
  struct sigaction sa {};
  sa.sa_handler = CountingHandler;
  sigemptyset(&sa.sa_mask);
  struct sigaction old_term {};
  struct sigaction old_int {};
  ASSERT_EQ(sigaction(SIGTERM, &sa, &old_term), 0);
  ASSERT_EQ(sigaction(SIGINT, &sa, &old_int), 0);

  MetricsConfig config;
  config.port = PickFreePort();
  MetricsServer* ms =
      MetricsStart(config, nullptr, nullptr, {}, nullptr);
  ASSERT_NE(ms, nullptr);
  ASSERT_TRUE(WaitForListen(config.port));

  struct sigaction cur {};
  ASSERT_EQ(sigaction(SIGTERM, nullptr, &cur), 0);
  EXPECT_EQ(cur.sa_handler, &CountingHandler);
  ASSERT_EQ(sigaction(SIGINT, nullptr, &cur), 0);
  EXPECT_EQ(cur.sa_handler, &CountingHandler);

  g_signal_count.store(0);
  ASSERT_EQ(raise(SIGTERM), 0);
  EXPECT_EQ(g_signal_count.load(), 1);

  MetricsStop(ms);
  sigaction(SIGTERM, &old_term, nullptr);
  sigaction(SIGINT, &old_int, nullptr);
}

TEST(MetricsTest, PortZeroDisables) {
  MetricsConfig config;
  config.port = 0;
  EXPECT_EQ(MetricsStart(config, nullptr, nullptr, {}, nullptr),
            nullptr);
  // Null handle is a no-op.
  MetricsStop(nullptr);
}

TEST(MetricsTest, LoopbackDetection) {
  EXPECT_TRUE(MetricsIsLoopback("127.0.0.1"));
  EXPECT_TRUE(MetricsIsLoopback("127.8.9.10"));
  EXPECT_TRUE(MetricsIsLoopback("::1"));
  EXPECT_TRUE(MetricsIsLoopback("::ffff:127.0.0.1"));
  EXPECT_FALSE(MetricsIsLoopback("10.0.0.1"));
  EXPECT_FALSE(MetricsIsLoopback("1.27.0.0"));
  EXPECT_FALSE(MetricsIsLoopback("::ffff:10.0.0.1"));
  EXPECT_FALSE(MetricsIsLoopback(""));
}

/// First non-loopback IPv4 address of this host, or empty.
std::string LocalNonLoopbackIp() {
  ifaddrs* ifs = nullptr;
  if (getifaddrs(&ifs) != 0) return {};
  std::string out;
  for (ifaddrs* i = ifs; i; i = i->ifa_next) {
    if (!i->ifa_addr || i->ifa_addr->sa_family != AF_INET) continue;
    char buf[INET_ADDRSTRLEN];
    auto* a = reinterpret_cast<sockaddr_in*>(i->ifa_addr);
    inet_ntop(AF_INET, &a->sin_addr, buf, sizeof(buf));
    if (std::string(buf).starts_with("127.")) continue;
    out = buf;
    break;
  }
  freeifaddrs(ifs);
  return out;
}

/// POSTs to `path` on ip:port and returns the HTTP status.
int PostStatus(const std::string& ip, uint16_t port,
               const std::string& path) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  inet_pton(AF_INET, ip.c_str(), &addr.sin_addr);
  if (connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr))) {
    close(fd);
    return -1;
  }
  std::string req = "POST " + path +
                    " HTTP/1.1\r\nHost: x\r\nConnection: close\r\n"
                    "Content-Length: 0\r\n\r\n";
  (void)!write(fd, req.data(), req.size());
  char buf[64] = {};
  ssize_t n = read(fd, buf, sizeof(buf) - 1);
  close(fd);
  return n > 12 ? std::atoi(buf + 9) : -1;
}

class MetricsAdminGuardTest : public ::testing::TestWithParam<bool> {};

// State-changing /api/v1 calls are unauthenticated, so they are
// refused from non-loopback addresses unless explicitly allowed.
TEST_P(MetricsAdminGuardTest, RemoteMutationsGated) {
  std::string ip = LocalNonLoopbackIp();
  if (ip.empty()) GTEST_SKIP() << "no non-loopback IPv4 address";
  bool allow_remote = GetParam();
  auto peers = std::make_unique<HdPeerRegistry>();
  MetricsConfig config;
  config.port = PickFreePort();
  config.admin_api_remote = allow_remote;
  MetricsServer* ms =
      MetricsStart(config, nullptr, peers.get(), {}, nullptr);
  ASSERT_NE(ms, nullptr);
  ASSERT_TRUE(WaitForListen(config.port));
  // /api/v1/relay/init is a POST with no side effects.
  EXPECT_EQ(PostStatus("127.0.0.1", config.port, "/api/v1/relay/init"),
            200);
  EXPECT_EQ(PostStatus(ip, config.port, "/api/v1/relay/init"),
            allow_remote ? 200 : 403);
  MetricsStop(ms);
}

INSTANTIATE_TEST_SUITE_P(RemoteFlag, MetricsAdminGuardTest,
                         ::testing::Bool());

}  // namespace
}  // namespace hyper_derp
