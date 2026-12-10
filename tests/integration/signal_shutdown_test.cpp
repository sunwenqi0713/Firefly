// signal_shutdown_test.cpp：POSIX 信号关停（第一批 1.3 + ADR-0010 的级联语义）。
//
// 子进程通过管道显式报告就绪，父进程再分别发送 SIGINT / SIGTERM。断言分两层：
//
//   进程门面（与引入实例之前一致）
//     - 有限时间内 WaitForShutdownFor() 返回 true，IsShutdown() 可观察，OK() 变 false；
//     - 重复信号不让进程提前终止，也不改变「只兑现一次」的关停语义；
//     - Clear() 之后重新 Init() 能再次等待关停（通知资源生命周期覆盖处理器可调用期，
//       休眠期攒下的旧通知被丢弃）。
//
//   实例级联（ADR-0010）
//     - 除默认实例外还有一个显式 Runtime（自带命名域与端口）。信号到达后它必须
//       被推到 kStopped，已建好的端点也随之拒绝写入——否则 WaitForShutdownFor()
//       只是回显一个进程标志，另一个实例的端口与线程永远不会被收拾。
//     - 排空预算约束：handler 卡在 8 秒的 sleep 里，默认 2 秒预算用尽后实例被强制
//       置停，等待者在预算附近返回，而不是陪 handler 耗到它自然返回。
//
// 仅 POSIX：Windows 走 SetConsoleCtrlHandler，没有可移植的「向子进程发送 Ctrl+C」路径。
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>

#include <fcntl.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "firefly/firefly.h"
#include "test_messages.pb.h"

namespace {

using namespace std::chrono_literals;
using firefly::test::CalcRequest;
using firefly::test::CalcResponse;
using firefly::test::Chatter;

// 子进程场景。父进程在 fork 之前设定，子进程按此分流。
constexpr int kModeBasic = 0;   // 进程门面 + 级联，两阶段（两次信号）
constexpr int kModeBudget = 1;  // 排空预算约束，单阶段
int g_mode = kModeBasic;

// 显式实例用固定端口。本用例已纳入 FIREFLY_PORT_LOCK_TESTS，与其它端口用例串行，
// 因此不会与 37531–37536 冲突；这里刻意不用命名域派生端口（派生范围写死在
// 37600+，那是别的用例的领地）。
constexpr char kBasicRepA[] = "tcp://127.0.0.1:37531";
constexpr char kBasicPubA[] = "tcp://127.0.0.1:37532";
constexpr char kBasicRepB[] = "tcp://127.0.0.1:37533";
constexpr char kBasicPubB[] = "tcp://127.0.0.1:37534";
constexpr char kBudgetRep[] = "tcp://127.0.0.1:37535";
constexpr char kBudgetPub[] = "tcp://127.0.0.1:37536";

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

std::shared_ptr<CalcRequest> AddRequest(std::int64_t a, std::int64_t b) {
  auto request = std::make_shared<CalcRequest>();
  request->set_a(a);
  request->set_b(b);
  return request;
}

// 建一个显式实例：命名域 + 显式端口，与默认域完全隔离。
std::shared_ptr<firefly::Runtime> MakeInstance(const char* domain,
                                               const char* rep,
                                               const char* pub) {
  firefly::RuntimeOptions options;
  options.domain = domain;
  options.discovery_rep_url = rep;
  options.discovery_pub_url = pub;
  auto runtime = firefly::Runtime::Create(options);
  if (!runtime) {
    std::fprintf(stderr, "child: Runtime::Create(%s) failed: code=%d %s\n",
                 domain, static_cast<int>(runtime.code),
                 runtime.message.c_str());
    return nullptr;
  }
  return runtime.value;
}

// 第 1 阶段：进程门面语义 + 信号级联到显式实例。
// 退出码 0 表示全部通过；非 0 由父进程打印。
int ChildBasic() {
  if (!firefly::Init("signal_shutdown_child")) return 10;

  // 信号路径必须把**所有**活实例停下来。默认实例由 Init() 建好（没有端点），
  // 这里再加一个真带端点的显式实例，级联才有可观察的后果。
  auto runtime = MakeInstance("signal-basic-a", kBasicRepA, kBasicPubA);
  if (!runtime) return 17;
  auto node = runtime->CreateNode("signal_node");
  if (!node) return 18;
  auto writer = node.value->CreateWriter<Chatter>("signal_channel");
  if (!writer) return 19;
  if (runtime->state() != firefly::RuntimeState::kRunning) return 20;

  Notify("READY1");
  const auto start = std::chrono::steady_clock::now();
  const bool signalled = firefly::WaitForShutdownFor(5000ms);
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();
  if (!signalled) return 11;
  if (!firefly::IsShutdown() || firefly::OK()) return 12;
  // 级联：等待返回时显式实例必须已经停在 kStopped。若信号只置了进程标志，
  // 这里会看到 kRunning——那正是 ADR-0010 要消灭的形态。
  if (runtime->state() != firefly::RuntimeState::kStopped) {
    std::fprintf(stderr, "child: instance state=%s after signal\n",
                 firefly::ToString(runtime->state()));
    return 21;
  }
  if (runtime->OK()) return 22;
  // 端点也被停掉了：关停后仍存活的句柄给确定的传输错误，而不是继续发。
  auto late = std::make_shared<Chatter>();
  late->set_seq(1);
  if (writer.value->Write(late) != firefly::WriteStatus::kTransportError) {
    std::fprintf(stderr, "child: Write after signal did not report transport error\n");
    return 23;
  }
  if (runtime->CreateNode("late_node")) return 24;  // 已关停实例拒绝新建
  // 没有卡住的 handler 时，排空应当很快结束，不该吃掉整个 5 秒预算。
  if (elapsed > 2500) {
    std::fprintf(stderr, "child: shutdown took %lldms with no in-flight handler\n",
                 static_cast<long long>(elapsed));
    return 25;
  }
  // 阻塞版本必须立即返回（关停标志已置位），而不是继续等待。
  firefly::WaitForShutdown();

  // 先放开端点与实例：析构会归还域租约并释放发现端口。
  writer.value.reset();
  node.value.reset();
  runtime.reset();

  firefly::Clear();
  // Clear 之后重新 Init：进程级关停标志复位，休眠期信号不影响新一代运行时。
  if (!firefly::Init("signal_shutdown_child")) return 13;
  if (firefly::IsShutdown() || !firefly::OK()) return 14;

  // 新一代运行时另用一个域与另一对端口：这里验的是信号级联，不该顺带依赖
  // 上一代端口是否已完全释放（那由 runtime_shutdown_test 守护）。
  auto runtime2 = MakeInstance("signal-basic-b", kBasicRepB, kBasicPubB);
  if (!runtime2) return 26;
  if (!runtime2->OK()) return 27;

  Notify("READY2");
  if (!firefly::WaitForShutdownFor(5000ms)) return 15;
  if (!firefly::IsShutdown() || firefly::OK()) return 16;
  if (runtime2->state() != firefly::RuntimeState::kStopped) return 28;

  firefly::Clear();
  runtime2.reset();
  Notify("DONE");
  return 0;
}

// 第 2 阶段：排空预算约束。handler 卡 8 秒，进程只给 2 秒预算。
int ChildBudget() {
  if (!firefly::Init("signal_shutdown_child")) return 30;
  auto runtime = MakeInstance("signal-budget", kBudgetRep, kBudgetPub);
  if (!runtime) return 31;
  auto node = runtime->CreateNode("budget_node");
  if (!node) return 32;

  std::atomic<bool> entered{false};
  std::atomic<bool> finished{false};
  auto service = node.value->CreateService<CalcRequest, CalcResponse>(
      "budget_service",
      [&](const std::shared_ptr<const CalcRequest>& request)
          -> firefly::ServiceResult<CalcResponse> {
        entered.store(true);
        std::this_thread::sleep_for(8s);  // 不可中断：关停不能靠 join 等它
        finished.store(true);
        auto response = std::make_shared<CalcResponse>();
        response->set_sum(request->a() + request->b());
        return {firefly::ErrorCode::kOk, response};
      });
  if (!service) return 33;
  auto client =
      node.value->CreateClient<CalcRequest, CalcResponse>("budget_service");
  if (!client) return 34;
  if (!client.value->WaitForService(3s)) return 35;

  // 请求必须在信号到达前真的进了 handler，否则「关停很快返回」可能只是
  // 因为没有在途回调可排空——这条断言是下面预算断言的前提。
  // 线程 detach：失败路径会直接 return，joinable 的 std::thread 析构会
  // std::terminate，把有意义的退出码换成 abort。客户端按值捕获，线程与
  // 局部变量不再有生命周期耦合。
  auto client_ptr = client.value;
  std::thread caller([client_ptr] {
    auto ignored = client_ptr->SendRequest(AddRequest(1, 2), 10s);
    (void)ignored;
  });
  caller.detach();
  for (int waited = 0; waited < 3000 && !entered.load(); waited += 10) {
    std::this_thread::sleep_for(10ms);
  }
  if (!entered.load()) {
    std::fprintf(stderr, "child: handler never entered\n");
    return 36;
  }

  Notify("READY1");
  const auto start = std::chrono::steady_clock::now();
  const bool signalled = firefly::WaitForShutdownFor(5000ms);
  const auto elapsed =
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::steady_clock::now() - start)
          .count();
  std::fprintf(stderr, "child: budget wait returned=%d after %lldms\n",
               signalled ? 1 : 0, static_cast<long long>(elapsed));
  if (!signalled) return 37;   // 5 秒还没等到 → 预算根本没生效
  if (elapsed < 1500) return 38;  // 提前返回 → 没等排空就置停了
  if (elapsed > 4000) return 39;  // 远超 2 秒预算 → 陪 handler 耗到底了
  if (runtime->state() != firefly::RuntimeState::kStopped) return 40;
  if (finished.load()) return 41;  // handler 应当仍卡在 sleep 里

  // 这里不能用普通 return：handler 还在 8 秒的 sleep 里，局部对象析构会关掉
  // Service，其 Shutdown 会 join worker 并再阻塞约 6 秒，把预算断言拖成超时。
  // 进程本就要退出，直接 _Exit 跳过析构（通知管道是裸 write，没有缓冲要刷）。
  std::fflush(nullptr);
  std::_Exit(0);
}

int ChildMain() { return g_mode == kModeBudget ? ChildBudget() : ChildBasic(); }

// 返回 0 表示子进程按契约退出；否则返回诊断用非零值。
// second_signal 为 0 表示只跑一阶段。
int RunScenario(const char* name, int mode, int first_signal, int first_repeats,
                int second_signal, int second_repeats) {
  g_mode = mode;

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

  if (result == 0 && second_signal != 0) {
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
  failures += RunScenario("sigint_then_sigterm", kModeBasic, SIGINT, 1, SIGTERM, 1);
  failures += RunScenario("repeated_signals", kModeBasic, SIGINT, 3, SIGTERM, 2);
  failures += RunScenario("drain_budget_bound", kModeBudget, SIGTERM, 1, 0, 0);
  if (failures != 0) {
    std::fprintf(stderr, "signal_shutdown_test: %d scenario(s) failed\n",
                 failures);
    return 1;
  }
  std::printf("signal_shutdown_test OK\n");
  return 0;
}
