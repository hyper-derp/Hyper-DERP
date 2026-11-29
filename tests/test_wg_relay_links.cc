/// @file test_wg_relay_links.cc
/// @brief Integration tests for the wg-relay link table — in
///        particular the iteration-1 invariant "each peer is
///        in at most one link" and the distinct error codes
///        the daemon surfaces when it's hit.
///
/// Drives `WgRelayLinkAddDetail` directly (no einheit channel
/// in the loop) so a star-topology config landing on the
/// limit produces a `kWgLinkLimitExceeded` outcome rather
/// than a silent drop.

#include <gtest/gtest.h>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cstdio>
#include <map>
#include <string>

#include "hyper_derp/server.h"
#include "hyper_derp/wg_relay.h"

namespace hyper_derp {
namespace {

uint16_t PickFreeUdpPort() {
  int fd = socket(AF_INET, SOCK_DGRAM, 0);
  if (fd < 0) return 0;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port = 0;
  if (bind(fd, reinterpret_cast<sockaddr*>(&addr),
            sizeof(addr)) < 0) {
    close(fd);
    return 0;
  }
  socklen_t len = sizeof(addr);
  getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &len);
  uint16_t p = ntohs(addr.sin_port);
  close(fd);
  return p;
}

class WgRelayLinkTest : public ::testing::Test {
 protected:
  void SetUp() override {
    cfg_.port = PickFreeUdpPort();
    ASSERT_NE(cfg_.port, 0);
    // Four peers — operator-distinct names with placeholder
    // endpoints. The link table operates on names; the
    // forwarder doesn't care about endpoint reachability for
    // these tests.
    for (auto name : {"alice", "bob", "carol", "dave"}) {
      WgRelayConfig::PeerEntry pe;
      pe.name = name;
      pe.endpoint = "127.0.0.1:1";
      cfg_.peers.push_back(std::move(pe));
    }
    relay_ = WgRelayStart(cfg_);
    ASSERT_NE(relay_, nullptr);
  }

  void TearDown() override {
    if (relay_) WgRelayStop(relay_);
  }

  WgRelayConfig cfg_;
  WgRelay* relay_ = nullptr;
};

// First link in any pairing succeeds.
TEST_F(WgRelayLinkTest, FirstLinkOk) {
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "alice", "bob"),
            kWgLinkOk);
}

// Star topology (alice ↔ {bob, carol, dave}) is exactly the
// runner config from the brief. The first link must succeed
// and the second + third must be rejected with the distinct
// link_limit_exceeded outcome — not a generic "link failed".
TEST_F(WgRelayLinkTest, StarTopologyRejectsExtraLinks) {
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "alice", "bob"),
            kWgLinkOk);
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "alice", "carol"),
            kWgLinkLimitExceeded);
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "alice", "dave"),
            kWgLinkLimitExceeded);
}

// Disjoint pairs (alice↔bob, carol↔dave) — the runner's
// fallback if it hits the limit — must succeed entirely.
TEST_F(WgRelayLinkTest, DisjointPairsBothOk) {
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "alice", "bob"),
            kWgLinkOk);
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "carol", "dave"),
            kWgLinkOk);
}

// Adding the literal same pair twice is the duplicate
// outcome — distinct from limit_exceeded so the runner can
// surface "this link already exists" cleanly.
TEST_F(WgRelayLinkTest, DuplicateRejected) {
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "alice", "bob"),
            kWgLinkOk);
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "alice", "bob"),
            kWgLinkDuplicate);
  // Reverse direction is also caught as duplicate, since
  // links are undirected.
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "bob", "alice"),
            kWgLinkDuplicate);
}

// Self-link rejected with its own outcome code.
TEST_F(WgRelayLinkTest, SelfLinkRejected) {
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "alice", "alice"),
            kWgLinkSelfLink);
}

// Unknown peer rejected with its own outcome code.
TEST_F(WgRelayLinkTest, UnknownPeerRejected) {
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "alice", "ghost"),
            kWgLinkUnknownPeer);
  EXPECT_EQ(WgRelayLinkAddDetail(relay_, "ghost", "alice"),
            kWgLinkUnknownPeer);
}

// Bool-returning wrapper preserves the success/failure
// invariant — any non-OK detail maps to false.
TEST_F(WgRelayLinkTest, BoolWrapperConsistent) {
  EXPECT_TRUE(WgRelayLinkAdd(relay_, "alice", "bob"));
  EXPECT_FALSE(WgRelayLinkAdd(relay_, "alice", "carol"));
  EXPECT_FALSE(WgRelayLinkAdd(relay_, "ghost", "alice"));
  EXPECT_FALSE(WgRelayLinkAdd(relay_, "alice", "alice"));
}

// The rendered config must parse as wg-quick input: every
// non-comment line inside a section is `Key = value` with a
// real value (no placeholder text).
void ExpectParseable(const std::string& cfg) {
  for (size_t pos = 0; pos < cfg.size();) {
    size_t end = cfg.find('\n', pos);
    if (end == std::string::npos) end = cfg.size();
    std::string line = cfg.substr(pos, end - pos);
    pos = end + 1;
    if (line.empty() || line[0] == '#' || line[0] == '[') continue;
    EXPECT_NE(line.find(" = "), std::string::npos) << line;
    EXPECT_EQ(line.find('('), std::string::npos) << line;
  }
}

TEST_F(WgRelayLinkTest, ShowConfigTemplateParses) {
  ASSERT_TRUE(WgRelayLinkAdd(relay_, "alice", "bob"));
  std::string cfg =
      WgRelayShowConfig(relay_, "alice", "relay.example:51820");
  ExpectParseable(cfg);
  EXPECT_NE(cfg.find("Endpoint            = relay.example:51820"),
            std::string::npos);
  EXPECT_NE(cfg.find("# AllowedIPs"), std::string::npos);
  EXPECT_NE(cfg.find("# Address"), std::string::npos);
}

TEST_F(WgRelayLinkTest, ShowConfigWithHints) {
  ASSERT_TRUE(WgRelayLinkAdd(relay_, "alice", "bob"));
  WgRelayConfigHints hints;
  hints.address = "10.99.0.1/24";
  hints.allowed_ips = "10.99.0.2/32";
  std::string cfg =
      WgRelayShowConfig(relay_, "alice", "relay.example:51820", hints);
  ExpectParseable(cfg);
  EXPECT_NE(cfg.find("Address      = 10.99.0.1/24"), std::string::npos);
  EXPECT_NE(cfg.find("AllowedIPs          = 10.99.0.2/32"),
            std::string::npos);
  EXPECT_EQ(WgRelayShowConfig(relay_, "nobody", "x:1"), "");
}

TEST_F(WgRelayLinkTest, RejectsUnsafeNamesAndLabels) {
  for (const char* bad : {"", "has space", "new\nline", "semi;colon",
                          "slash/name"}) {
    EXPECT_FALSE(WgRelayPeerAdd(relay_, bad, "127.0.0.1:2", ""))
        << bad;
  }
  EXPECT_FALSE(
      WgRelayPeerAdd(relay_, std::string(65, 'a'), "127.0.0.1:2", ""));
  EXPECT_FALSE(WgRelayPeerAdd(relay_, "eve", "127.0.0.1:2",
                              "label\nlink alice eve"));
  EXPECT_FALSE(WgRelayPeerAdd(relay_, "eve", "127.0.0.1:2", " lead"));
  EXPECT_FALSE(WgRelayPeerAdd(relay_, "eve", "127.0.0.1:2",
                              std::string(129, 'x')));
  EXPECT_TRUE(WgRelayPeerAdd(relay_, "eve.v2_x-1", "127.0.0.1:2",
                             "Eve's phone (work)"));
}

TEST_F(WgRelayLinkTest, RejectsMalformedPubkeys) {
  const std::string good = "xTIBA5rboUvnH4htodjb6e697QjLERt1NAB4mZqp8Dg=";
  EXPECT_TRUE(WgRelayPeerKey(relay_, "alice", good));
  for (const std::string& bad :
       {std::string("AAAA"), good.substr(0, 43), good + "=",
        std::string("xTIBA5rboUvnH4htodjb6e697QjLERt1NAB4mZqp8D =")}) {
    EXPECT_FALSE(WgRelayPeerKey(relay_, "alice", bad)) << bad;
  }
  // Empty clears.
  EXPECT_TRUE(WgRelayPeerKey(relay_, "alice", ""));
}

class WgRelayRosterTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/hd_wg_roster_XXXXXX";
    ASSERT_NE(mkdtemp(tmpl), nullptr);
    dir_ = tmpl;
    cfg_.roster_path = dir_ + "/roster";
    cfg_.port = PickFreeUdpPort();
  }
  void TearDown() override {
    std::remove(cfg_.roster_path.c_str());
    std::remove((cfg_.roster_path + ".tmp").c_str());
    rmdir(dir_.c_str());
  }
  std::string dir_;
  WgRelayConfig cfg_;
};

TEST_F(WgRelayRosterTest, LabelsSurviveRestart) {
  const std::string key = "xTIBA5rboUvnH4htodjb6e697QjLERt1NAB4mZqp8Dg=";
  {
    WgRelay* r = WgRelayStart(cfg_);
    ASSERT_NE(r, nullptr);
    ASSERT_TRUE(WgRelayPeerAdd(r, "nokey", "127.0.0.1:2", "Bob NAS"));
    ASSERT_TRUE(WgRelayPeerAdd(r, "keyed", "127.0.0.1:3", "Alice (home)"));
    ASSERT_TRUE(WgRelayPeerKey(r, "keyed", key));
    ASSERT_TRUE(WgRelayPeerAdd(r, "bare", "127.0.0.1:4", ""));
    ASSERT_TRUE(WgRelayLinkAdd(r, "nokey", "keyed"));
    WgRelayStop(r);
  }
  cfg_.port = PickFreeUdpPort();
  WgRelay* r = WgRelayStart(cfg_);
  ASSERT_NE(r, nullptr);
  std::map<std::string, WgRelayPeerInfo> by_name;
  for (auto& p : WgRelayListPeers(r)) by_name[p.name] = p;
  ASSERT_EQ(by_name.size(), 3u);
  EXPECT_EQ(by_name["nokey"].label, "Bob NAS");
  EXPECT_EQ(by_name["nokey"].pubkey_b64, "");
  EXPECT_EQ(by_name["keyed"].label, "Alice (home)");
  EXPECT_EQ(by_name["keyed"].pubkey_b64, key);
  EXPECT_EQ(by_name["bare"].label, "");
  EXPECT_EQ(WgRelayListLinks(r).size(), 1u);
  WgRelayStop(r);
}

}  // namespace
}  // namespace hyper_derp
