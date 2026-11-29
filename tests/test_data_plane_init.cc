/// @file test_data_plane_init.cc
/// @brief Data plane startup failure handling.

#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdlib>
#include <memory>

#include <gtest/gtest.h>

#include "hyper_derp/data_plane.h"

namespace hyper_derp {
namespace {

/// Makes io_uring_setup fail with ENOSYS for this process,
/// like Docker's default seccomp profile does since moby 25.
/// Returns false if the filter could not be installed.
bool BlockIoUringSetup() {
  struct sock_filter filter[] = {
      BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
               offsetof(struct seccomp_data, nr)),
      BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, __NR_io_uring_setup,
               0, 1),
      BPF_STMT(BPF_RET | BPF_K,
               SECCOMP_RET_ERRNO | (ENOSYS & SECCOMP_RET_DATA)),
      BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
  };
  struct sock_fprog prog = {
      .len = sizeof(filter) / sizeof(filter[0]),
      .filter = filter,
  };
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) return false;
  return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &prog) == 0;
}

// Child exit codes.
constexpr int kChildOk = 0;
constexpr int kChildNoSeccomp = 2;
constexpr int kChildInitFailed = 3;
constexpr int kChildRunReturnedZero = 4;

// Regression: when io_uring was blocked, every worker logged
// "ring init failed", DpRun returned 0 and the daemon exited
// with status 0 — so `restart: on-failure` never restarted it.
TEST(DataPlaneInitTest, RingInitFailureFailsRun) {
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    // A hang here (workers not stopped) is a failure too.
    alarm(10);
    if (!BlockIoUringSetup()) _exit(kChildNoSeccomp);
    auto ctx = std::make_unique<Ctx>();
    if (DpInit(ctx.get(), 4) != 0) _exit(kChildInitFailed);
    int rc = DpRun(ctx.get());
    DpDestroy(ctx.get());
    _exit(rc == -1 ? kChildOk : kChildRunReturnedZero);
  }
  int status = 0;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  ASSERT_TRUE(WIFEXITED(status))
      << "child killed by signal " << WTERMSIG(status);
  if (WEXITSTATUS(status) == kChildNoSeccomp) {
    GTEST_SKIP() << "seccomp filters unavailable";
  }
  EXPECT_EQ(WEXITSTATUS(status), kChildOk);
}

}  // namespace
}  // namespace hyper_derp
