// signal_shutdown_test.cpp：POSIX 信号关停安全（第一批 1.3）。
//
// 子进程通过管道显式报告就绪，父进程再分别发送 SIGINT / SIGTERM。断言：
//   - 有限时间内 WaitForShutdownFor() 返回 true，IsShutdown() 可观察，OK() 变 false；
//   - 重复信号不让进程提前终止，也不改变「只兑现一次」的关停语义；
//   - Clear() 之后重新 Init() 能再次等待关停（通知资源生命周期覆盖处理器可调用期，
//     休眠期攒下的旧通知被丢弃）。
// 子进程完成上述检查后正常退出，退出码 0 由父进程校验。
//
// 仅 POSIX：Windows 走 SetConsoleCtrlHandler，没有可移植的「向子进程发送 Ctrl+C」路径。
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "firefly/firefly.h"

namespace {

int g_notify_fd = -1;

void Notify(const char* text) {
  if (g_notify_fd < 0) return;
  const std::string line = std::string(text) + "\n";
  ssize_t written = ::write(g_notify_fd, line.data(), line.size());
  (void)written;
}

// 读一行就绪标记；超时或读到 EOF 返回 false。
bool ReadLine(int fd, std::string* out, int timeout_ms) {
  out->clear();
  for (int waited = 0; waited < timeout_ms; waited += 10) {
    char c = 0;
    const ssize_t n = ::read(fd, &c, 1);
    if (n == 1) {
      if (c == '\n') return true;
      out->push_back(c);
      continue;
    }
    if (n < 0 && errno == EINTR) continue;
    if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK) return false;
    ::usleep(10 * 1000);
  }
  return false;
}

int ChildMain() {
  if (!firefly::Init("signal_shutdown_child")) return 10;
  Notify("READY1");

  if (!firefly::WaitForShutdownFor(std::chrono::milliseconds(5000))) return 11;
  if (!firefly::IsShutdown() || firefly::OK()) return 12;
  // 阻塞版本必须立即返回（关停标志已置位），而不是继续等待。
  firefly::WaitForShutdown();

  firefly::Clear();
  // Clear 之后重新 Init：进程级关停标志复位，休眠期信号不影响新一代运行时。
  if (!firefly::Init("signal_shutdown_child")) return 13;
  if (firefly::IsShutdown() || !firefly::OK()) return 14;

  Notify("READY2");
  if (!firefly::WaitForShutdownFor(std::chrono::milliseconds(5000))) return 15;
  if (!firefly::IsShutdown() || firefly::OK()) return 16;

  firefly::Clear();
  Notify("DONE");
  return 0;
}

// 返回 0 表示子进程按契约退出；否则返回诊断用非零值。
int RunScenario(const char* name, int first_signal, int first_repeats,
                int second_signal, int second_repeats) {
  int notify_pipe[2] = {-1, -1};
  if (::pipe(notify_pipe) != 0) {
    std::fprintf(stderr, "%s: pipe() failed: %s\n", name, std::strerror(errno));
    return 1;
  }
  // 读端非阻塞：子进程未按时就绪时 ReadLine 能按超时返回，而不是永久阻塞。
  const int flags = ::fcntl(notify_pipe[0], F_GETFL, 0);
  if (flags >= 0) ::fcntl(notify_pipe[0], F_SETFL, flags | O_NONBLOCK);

  const pid_t pid = ::fork();
  if (pid < 0) {
    std::fprintf(stderr, "%s: fork() failed: %s\n", name, std::strerror(errno));
    ::close(notify_pipe[0]);
    ::close(notify_pipe[1]);
    return 1;
  }
  if (pid == 0) {
    ::close(notify_pipe[0]);
    g_notify_fd = notify_pipe[1];
    const int code = ChildMain();
    ::close(g_notify_fd);
    ::_exit(code);
  }

  ::close(notify_pipe[1]);
  int result = 0;
  std::string line;

  auto wait_for_child = [&](int* status_out) {
    for (int waited = 0; waited < 6000; waited += 20) {
      const pid_t r = ::waitpid(pid, status_out, WNOHANG);
      if (r == pid) return true;
      if (r < 0) return false;
      ::usleep(20 * 1000);
    }
    return false;
  };

  auto fail = [&](const char* what) {
    std::fprintf(stderr, "%s: %s\n", name, what);
    ::kill(pid, SIGKILL);
    int status = 0;
    ::waitpid(pid, &status, 0);
    result = 1;
  };

  if (!ReadLine(notify_pipe[0], &line, 5000) || line != "READY1") {
    fail("child never reported READY1");
  } else {
    for (int i = 0; i < first_repeats; ++i) {
      if (::kill(pid, first_signal) != 0) {
        fail("kill(first signal) failed");
        break;
      }
    }
  }

  if (result == 0) {
    if (!ReadLine(notify_pipe[0], &line, 5000) || line != "READY2") {
      fail("child did not survive repeated signals / did not re-init");
    } else {
      for (int i = 0; i < second_repeats; ++i) {
        if (::kill(pid, second_signal) != 0) {
          fail("kill(second signal) failed");
          break;
        }
      }
    }
  }

  if (result == 0) {
    int status = 0;
    if (!wait_for_child(&status)) {
      fail("child did not exit within 6s");
    } else if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
      std::fprintf(stderr, "%s: child exit=%d signal=%d\n", name,
                   WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                   WIFSIGNALED(status) ? WTERMSIG(status) : 0);
      result = 1;
    }
  }

  ::close(notify_pipe[0]);
  return result;
}

}  // namespace

int main() {
  int failures = 0;
  failures += RunScenario("sigint_then_sigterm", SIGINT, 1, SIGTERM, 1);
  failures += RunScenario("repeated_signals", SIGINT, 3, SIGTERM, 2);
  if (failures != 0) {
    std::fprintf(stderr, "signal_shutdown_test: %d scenario(s) failed\n",
                 failures);
    return 1;
  }
  std::printf("signal_shutdown_test OK\n");
  return 0;
}
