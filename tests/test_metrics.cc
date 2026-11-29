/// @file test_metrics.cc
/// @brief Unit tests for the metrics HTTP server lifecycle.

#include "hyper_derp/metrics.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <csignal>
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

}  // namespace
}  // namespace hyper_derp
