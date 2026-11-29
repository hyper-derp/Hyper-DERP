/// @file test_web_auth.cc
/// @brief Unit tests for web UI authentication state.

#include "hyper_derp/web_auth.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <string>

#include <gtest/gtest.h>

namespace hyper_derp {
namespace {

constexpr const char* kPw = "correct-horse-battery";

class WebAuthTest : public ::testing::Test {
 protected:
  WebAuthTest() : auth_([this] { return now_; }) {}

  void SetUp() override { ASSERT_TRUE(auth_.SetPassword(kPw)); }

  std::string LoginOk() {
    std::string tok;
    EXPECT_EQ(auth_.Login("1.2.3.4", kPw, &tok),
              WebLoginResult::kOk);
    return tok;
  }

  uint64_t now_ = 1000;
  WebAuth auth_;
};

TEST_F(WebAuthTest, RejectsShortPassword) {
  EXPECT_FALSE(auth_.SetPassword("short"));
}

TEST_F(WebAuthTest, LoginCreatesSession) {
  std::string tok = LoginOk();
  EXPECT_EQ(tok.size(), 64u);
  auto s = auth_.Session(tok);
  ASSERT_TRUE(s);
  EXPECT_EQ(s->csrf.size(), 32u);
  EXPECT_EQ(auth_.SessionCount(), 1u);
}

TEST_F(WebAuthTest, WrongPasswordNoSession) {
  std::string tok;
  EXPECT_EQ(auth_.Login("1.2.3.4", "wrong-password", &tok),
            WebLoginResult::kBadPassword);
  EXPECT_TRUE(tok.empty());
  EXPECT_EQ(auth_.SessionCount(), 0u);
}

TEST_F(WebAuthTest, NoPasswordSetRejectsEverything) {
  WebAuth empty([this] { return now_; });
  std::string tok;
  EXPECT_EQ(empty.Login("a", "", &tok),
            WebLoginResult::kBadPassword);
}

TEST_F(WebAuthTest, LockoutAfterRepeatedFailures) {
  std::string tok;
  for (int i = 0; i < kWebMaxFailures - 1; i++) {
    EXPECT_EQ(auth_.Login("9.9.9.9", "nope-nope-nope", &tok),
              WebLoginResult::kBadPassword);
  }
  EXPECT_EQ(auth_.Login("9.9.9.9", "nope-nope-nope", &tok),
            WebLoginResult::kLockedOut);
  // Even the right password is refused while locked out.
  EXPECT_EQ(auth_.Login("9.9.9.9", kPw, &tok),
            WebLoginResult::kLockedOut);
  // Other addresses are unaffected.
  EXPECT_EQ(auth_.Login("1.2.3.4", kPw, &tok), WebLoginResult::kOk);
  // The lockout expires.
  now_ += kWebFailureWindowSec;
  EXPECT_EQ(auth_.Login("9.9.9.9", kPw, &tok), WebLoginResult::kOk);
}

TEST_F(WebAuthTest, SuccessResetsFailures) {
  std::string tok;
  for (int i = 0; i < kWebMaxFailures - 1; i++) {
    auth_.Login("5.5.5.5", "nope-nope-nope", &tok);
  }
  EXPECT_EQ(auth_.Login("5.5.5.5", kPw, &tok), WebLoginResult::kOk);
  EXPECT_EQ(auth_.Login("5.5.5.5", "nope-nope-nope", &tok),
            WebLoginResult::kBadPassword);
}

TEST_F(WebAuthTest, SessionExpires) {
  std::string tok = LoginOk();
  now_ += kWebSessionTtlSec - 1;
  EXPECT_TRUE(auth_.Session(tok));
  now_ += 1;
  EXPECT_FALSE(auth_.Session(tok));
}

TEST_F(WebAuthTest, LogoutEndsSession) {
  std::string tok = LoginOk();
  auth_.Logout(tok);
  EXPECT_FALSE(auth_.Session(tok));
}

TEST_F(WebAuthTest, UnknownAndEmptyTokens) {
  EXPECT_FALSE(auth_.Session(""));
  EXPECT_FALSE(auth_.Session("deadbeef"));
}

TEST_F(WebAuthTest, CsrfMustMatchSession) {
  std::string a = LoginOk();
  std::string b = LoginOk();
  auto sa = auth_.Session(a);
  auto sb = auth_.Session(b);
  ASSERT_TRUE(sa && sb);
  EXPECT_TRUE(auth_.CheckCsrf(a, sa->csrf));
  EXPECT_FALSE(auth_.CheckCsrf(a, sb->csrf));
  EXPECT_FALSE(auth_.CheckCsrf(a, ""));
  EXPECT_FALSE(auth_.CheckCsrf("nope", sa->csrf));
}

TEST_F(WebAuthTest, ChangePasswordKeepsOnlyCaller) {
  std::string keep = LoginOk();
  std::string other = LoginOk();
  EXPECT_FALSE(auth_.ChangePassword("wrong-current", "new-password-1",
                                    keep));
  EXPECT_FALSE(auth_.ChangePassword(kPw, "short", keep));
  ASSERT_TRUE(auth_.ChangePassword(kPw, "new-password-1", keep));
  EXPECT_TRUE(auth_.Session(keep));
  EXPECT_FALSE(auth_.Session(other));
  std::string tok;
  EXPECT_EQ(auth_.Login("1.2.3.4", kPw, &tok),
            WebLoginResult::kBadPassword);
  EXPECT_EQ(auth_.Login("1.2.3.4", "new-password-1", &tok),
            WebLoginResult::kOk);
}

TEST_F(WebAuthTest, HashRoundTrip) {
  WebAuth other([this] { return now_; });
  ASSERT_TRUE(other.SetPasswordHash(auth_.PasswordHash()));
  std::string tok;
  EXPECT_EQ(other.Login("x", kPw, &tok), WebLoginResult::kOk);
  EXPECT_FALSE(other.SetPasswordHash("not-a-hash"));
  EXPECT_FALSE(other.SetPasswordHash(""));
}

TEST(WebTokenTest, RandomTokensDiffer) {
  EXPECT_NE(WebRandomToken(), WebRandomToken());
  EXPECT_EQ(WebRandomToken(8).size(), 16u);
}

TEST(WebTokenTest, GeneratedPasswordShape) {
  std::string pw = WebGeneratePassword();
  ASSERT_EQ(pw.size(), 19u);
  for (size_t i = 0; i < pw.size(); i++) {
    if (i % 5 == 4) {
      EXPECT_EQ(pw[i], '-');
    } else {
      EXPECT_NE(std::string("abcdefghjkmnpqrstuvwxyz23456789")
                    .find(pw[i]),
                std::string::npos);
    }
  }
  EXPECT_GE(pw.size(), kWebMinPasswordLen);
}

class WebPasswordFileTest : public ::testing::Test {
 protected:
  void SetUp() override {
    char tmpl[] = "/tmp/hd_web_auth_XXXXXX";
    ASSERT_NE(mkdtemp(tmpl), nullptr);
    dir_ = tmpl;
    path_ = dir_ + "/web-ui.passwd";
  }
  void TearDown() override {
    std::remove(path_.c_str());
    rmdir(dir_.c_str());
  }
  std::string dir_;
  std::string path_;
};

TEST_F(WebPasswordFileTest, GeneratesPersistsAndReloads) {
  WebAuth a;
  auto init = WebLoadOrCreatePassword(&a, path_, "");
  ASSERT_FALSE(init.generated.empty());
  EXPECT_TRUE(init.persisted);
  EXPECT_TRUE(init.error.empty());
  struct stat st {};
  ASSERT_EQ(stat(path_.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600u);

  WebAuth b;
  auto again = WebLoadOrCreatePassword(&b, path_, "");
  EXPECT_TRUE(again.generated.empty());
  EXPECT_TRUE(again.persisted);
  std::string tok;
  EXPECT_EQ(b.Login("x", init.generated, &tok), WebLoginResult::kOk);
}

TEST_F(WebPasswordFileTest, EnvPasswordWinsAndIsNotPersisted) {
  WebAuth a;
  auto init = WebLoadOrCreatePassword(&a, path_, "from-the-env-1");
  EXPECT_TRUE(init.generated.empty());
  EXPECT_FALSE(init.persisted);
  EXPECT_NE(access(path_.c_str(), F_OK), 0);
  std::string tok;
  EXPECT_EQ(a.Login("x", "from-the-env-1", &tok), WebLoginResult::kOk);
}

TEST_F(WebPasswordFileTest, ShortEnvPasswordIsAnError) {
  WebAuth a;
  auto init = WebLoadOrCreatePassword(&a, path_, "short");
  EXPECT_FALSE(init.error.empty());
  EXPECT_TRUE(a.PasswordHash().empty());
}

TEST_F(WebPasswordFileTest, CorruptFileIsReplaced) {
  { std::ofstream(path_) << "garbage\n"; }
  WebAuth a;
  auto init = WebLoadOrCreatePassword(&a, path_, "");
  EXPECT_FALSE(init.error.empty());
  EXPECT_FALSE(init.generated.empty());
  EXPECT_TRUE(init.persisted);
}

TEST_F(WebPasswordFileTest, UnwritablePathKeepsPasswordInMemory) {
  WebAuth a;
  auto init =
      WebLoadOrCreatePassword(&a, dir_ + "/missing/dir/pw", "");
  EXPECT_FALSE(init.generated.empty());
  EXPECT_FALSE(init.persisted);
  std::string tok;
  EXPECT_EQ(a.Login("x", init.generated, &tok), WebLoginResult::kOk);
}

}  // namespace
}  // namespace hyper_derp
