// callback_contract_test.cpp：回调异常日志 + 回调/Observe 互斥契约（阶段二任务5）。
//
// 失败时打印「FAIL: check <id> (<名字>) | <现场>」并返回该 id 作为退出码；
// 一条 PASS 行作为成功标志。ctest 只显示输出不回显退出码，靠 id 定位断言。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

#include "firefly/firefly.h"
#include "test_messages.pb.h"

using firefly::test::Chatter;

static int Fail(int id, const char* name, const std::string& detail) {
  std::printf("FAIL: check %d (%s)", id, name);
  if (!detail.empty()) std::printf(" | %s", detail.c_str());
  std::printf("\n");
  std::fflush(stdout);
  return id;
}

#define FF_REQUIRE(cond, id, name, detail_expr)     \
  do {                                              \
    if (!(cond)) {                                  \
      std::string detail__ = (detail_expr);         \
      return Fail((id), (name), detail__);          \
    }                                               \
  } while (false)

static Chatter MakeMsg(int seq);

static bool WaitUntil(const std::function<bool()>& pred,
                      std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  return pred();
}

// 单次 Write 可能落在订阅握手完成之前被静默丢弃；以「观察到结果」为条件
// 重发，而不是写一次再固定等几百毫秒。
static bool WriteUntil(const std::shared_ptr<firefly::Writer<Chatter>>& writer,
                       const std::function<bool()>& pred,
                       std::chrono::milliseconds timeout, int first_seq = 1) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  int offset = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    if (pred()) return true;
    writer->Write(MakeMsg(first_seq + offset));
    ++offset;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return pred();
}

static bool FileContains(const char* path, const std::string& needle) {
  FILE* f = std::fopen(path, "r");
  if (f == nullptr) return false;
  std::string content;
  char buf[512];
  while (std::fgets(buf, sizeof(buf), f)) content += buf;
  std::fclose(f);
  return content.find(needle) != std::string::npos;
}

static std::string FileDump(const char* path, std::size_t limit = 400) {
  FILE* f = std::fopen(path, "r");
  if (f == nullptr) return std::string("<no log file>");
  std::string content;
  char buf[512];
  while (std::fgets(buf, sizeof(buf), f)) content += buf;
  std::fclose(f);
  if (content.empty()) return std::string("<empty>");
  if (content.size() > limit) content = content.substr(0, limit) + "...";
  return content;
}

static Chatter MakeMsg(int seq) {
  Chatter m;
  m.set_seq(seq);
  return m;
}

// 保存/恢复 stderr 的文件描述符：CI 上没有控制终端，freopen("/dev/tty")
// 会失败并把 stderr 关掉，恢复后所有日志静默丢弃。dup/dup2 两种平台都有。
static int SuggestFd(int fd) {
#ifdef _WIN32
  return _dup(fd);
#else
  return dup(fd);
#endif
}

static bool RestoreFd(int saved, int fd) {
  if (saved < 0) return false;
  std::fflush(stderr);
#ifdef _WIN32
  const bool ok = _dup2(saved, fd) == 0;
  _close(saved);
#else
  const bool ok = dup2(saved, fd) >= 0;
  close(saved);
#endif
  return ok;
}

int main() {
  firefly::Init("callback_contract_test");
  auto node = firefly::CreateNode("callback_node").value;

  // 1. 回调内抛异常不崩溃，且记录带 channel 名的 ERROR 日志（捕获 stderr）。
  // 重定向 stderr 到临时文件以检查日志内容。
  const char* log_path = "callback_contract_stderr.log";
  std::atomic<int> delivered{0};
  {
    auto cb = [&delivered](const firefly::MessageContext&,
                           const std::shared_ptr<const Chatter>&) {
      ++delivered;
      throw std::runtime_error("boom-from-callback");
      return firefly::CallbackResult::kOk;
    };
    auto reader = node->CreateReader<Chatter>("cb_throw_ch", cb).value;
    auto writer = node->CreateWriter<Chatter>("cb_throw_ch").value;

    const int saved_stderr = SuggestFd(2);
    std::fflush(stderr);
    const bool redirected = (std::freopen(log_path, "w", stderr) != nullptr);
    // 等到日志里真的出现回调异常，而不是「写一帧 + 睡 300ms」。
    const bool logged = WriteUntil(
        writer, [&] { return FileContains(log_path, "boom-from-callback"); },
        std::chrono::seconds(3));
    RestoreFd(saved_stderr, 2);
    if (!redirected) {
      std::printf("NOTE: stderr 重定向不可用，日志内容断言跳过\n");
      std::fflush(stdout);
    } else if (!logged) {
      std::printf("NOTE: 3s 内未见异常日志；日志内容=%s\n",
                  FileDump(log_path).c_str());
      std::fflush(stdout);
    }

    FF_REQUIRE(delivered.load() >= 1, 10, "callback still dispatched",
               "delivered=" + std::to_string(delivered.load()));
    // 进程未崩溃即证明异常被捕获；检查日志含 channel 名与 what()
    if (redirected) {
      FF_REQUIRE(FileContains(log_path, "cb_throw_ch"), 11, "log has channel name",
                 FileDump(log_path));
      FF_REQUIRE(FileContains(log_path, "boom-from-callback"), 12,
                 "log has exception text", FileDump(log_path));
    }
  }
  std::printf("stage 1 ok: callback exception isolated\n");

  // 2. 回调模式与 Observe 互斥：回调模式下 GetAllObserved() 恒空。
  {
    std::atomic<int> cb2{0};
    auto cb_reader = node->CreateReader<Chatter>(
        "cb_observe_ch",
        [&cb2](const firefly::MessageContext&,
               const std::shared_ptr<const Chatter>&) {
          ++cb2;
          return firefly::CallbackResult::kOk;
        }).value;
    auto writer = node->CreateWriter<Chatter>("cb_observe_ch").value;
    // 回调模式下只要有一帧送达就足以判定，重发覆盖订阅握手窗口。
    FF_REQUIRE(WriteUntil(writer, [&] { return cb2.load() >= 1; },
                          std::chrono::seconds(3)),
               20, "callback mode delivery",
               "cb2=" + std::to_string(cb2.load()));
    const auto observed = cb_reader->GetAllObserved();
    FF_REQUIRE(observed.empty(), 21, "callback mode has empty queue",
               "GetAllObserved().size()=" + std::to_string(observed.size()));
    FF_REQUIRE(cb_reader->Empty(), 22, "callback mode Empty()",
               "widget queue not empty");
  }
  std::printf("stage 2 ok: callback/Observe mutual exclusion\n");

  // 3. Observe 模式（传 nullptr）：回调不触发，数据入队可拉取。
  {
    firefly::ReaderConfig cfg;
    cfg.channel_name = "observe_only_ch";
    cfg.qos_profile.depth = 5;
    auto obs_reader = node->CreateReader<Chatter>(cfg, nullptr).value;
    auto writer = node->CreateWriter<Chatter>("observe_only_ch").value;
    // Observe 模式的送达判据是队列非空；同样用重发覆盖握手窗口。
    FF_REQUIRE(WriteUntil(writer, [&] { return !obs_reader->Empty(); },
                          std::chrono::seconds(3), 42),
               30, "observe mode delivery", "queue still empty");
    auto all = obs_reader->GetAllObserved();
    FF_REQUIRE(all.size() >= 1, 31, "observe mode frames",
               "GetAllObserved().size()=" + std::to_string(all.size()));
    // 重发会写入多帧，最后一帧才是 42；用「包含 42」判定，不依赖帧数。
    bool saw42 = false;
    std::string seqs;
    for (const auto& msg : all) {
      if (msg->seq() == 42) saw42 = true;
      seqs += std::to_string(msg->seq()) + ",";
    }
    FF_REQUIRE(saw42, 32, "observe mode saw seq 42", "seqs=" + seqs);
  }

  firefly::Clear();
  std::printf("PASS: callback_contract_test\n");
  return 0;
}
