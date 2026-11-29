/// @file test_config.cc
/// @brief Tests for the daemon YAML config loader.

#include "hyper_derp/config.h"

#include <unistd.h>

#include <cstdio>
#include <string>

#include <gtest/gtest.h>

#include "hyper_derp/server.h"

namespace hyper_derp {
namespace {

class ConfigTest : public ::testing::Test {
 protected:
  void SetUp() override {
    path_ = "/tmp/hd-config-test-" + std::to_string(getpid()) +
            ".yaml";
  }
  void TearDown() override { unlink(path_.c_str()); }

  void Write(const std::string& yaml) {
    FILE* f = fopen(path_.c_str(), "w");
    ASSERT_NE(f, nullptr);
    fputs(yaml.c_str(), f);
    fclose(f);
  }

  std::string path_;
  ServerConfig cfg_;
};

TEST_F(ConfigTest, WebUiDefaults) {
  Write("port: 3340\n");
  ASSERT_TRUE(LoadConfig(path_.c_str(), &cfg_));
  EXPECT_TRUE(cfg_.web_ui.enabled);
  EXPECT_EQ(cfg_.web_ui.bind, "127.0.0.1");
  EXPECT_EQ(cfg_.web_ui.port, 8080);
  EXPECT_TRUE(cfg_.web_ui.password_file.empty());
}

TEST_F(ConfigTest, WebUiBlock) {
  Write(
      "web_ui:\n"
      "  enabled: true\n"
      "  bind: 0.0.0.0\n"
      "  port: 9443\n"
      "  password_file: /tmp/pw\n"
      "  tls_cert: /tmp/c.pem\n"
      "  tls_key: /tmp/k.pem\n"
      "  public_host: relay.example.com\n");
  ASSERT_TRUE(LoadConfig(path_.c_str(), &cfg_));
  EXPECT_EQ(cfg_.web_ui.bind, "0.0.0.0");
  EXPECT_EQ(cfg_.web_ui.port, 9443);
  EXPECT_EQ(cfg_.web_ui.password_file, "/tmp/pw");
  EXPECT_EQ(cfg_.web_ui.tls_cert, "/tmp/c.pem");
  EXPECT_EQ(cfg_.web_ui.tls_key, "/tmp/k.pem");
  EXPECT_EQ(cfg_.web_ui.public_host, "relay.example.com");
}

TEST_F(ConfigTest, WebUiDisabled) {
  Write("web_ui:\n  enabled: false\n");
  ASSERT_TRUE(LoadConfig(path_.c_str(), &cfg_));
  EXPECT_FALSE(cfg_.web_ui.enabled);
}

TEST_F(ConfigTest, WebUiRejectsBadPort) {
  Write("web_ui:\n  port: 70000\n");
  EXPECT_FALSE(LoadConfig(path_.c_str(), &cfg_));
}

TEST_F(ConfigTest, WebUiRejectsHalfTls) {
  Write("web_ui:\n  tls_cert: /tmp/c.pem\n");
  auto r = LoadConfig(path_.c_str(), &cfg_);
  ASSERT_FALSE(r);
  EXPECT_NE(r.error().message.find("tls_cert"), std::string::npos);
}

}  // namespace
}  // namespace hyper_derp
