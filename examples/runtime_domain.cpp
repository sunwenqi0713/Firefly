// 使用示例：实例级运行时（Runtime）、通信域与有界排空
//
// 演示：
//   1. 同进程并存两个实例、两个域：关停 A 时 B 照常收发；
//   2. 同域的两个实例共享发现中心：一侧关停，另一侧在途的请求照常拿到回复；
//   3. 排空预算：已进入 handler 的 RPC 跑完并回复，Shutdown 才返回；
//   4. 关停后的确定答案：存活句柄 Write → kTransportError，其余 → kNotReady。
//
// 与 firefly::Init()/Clear() 的区别：显式实例不需要先 Init()，各自拥有通信域、
// 节点名表与关停状态；关停一个不置进程标志，也不波及其他实例（ADR-0010）。
//
// 消息类型使用 tests/test_messages.proto 生成的 firefly::test::*。

#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <thread>

#include "firefly/firefly.h"
#include "test_messages.pb.h"

using firefly::ErrorCode;
using firefly::Runtime;
using firefly::RuntimeOptions;
using firefly::RuntimeState;
using firefly::WriteStatus;
using firefly::test::CalcRequest;
using firefly::test::CalcResponse;
using firefly::test::Chatter;

namespace {

using namespace std::chrono_literals;

int g_failures = 0;

void Check(bool ok, const char* what) {
  std::printf("  [%s] %s\n", ok ? "ok" : "FAIL", what);
  if (!ok) ++g_failures;
}

const char* WriteStatusName(WriteStatus status) {
  switch (status) {
    case WriteStatus::kAccepted: return "kAccepted";
    case WriteStatus::kNoSubscriber: return "kNoSubscriber";
    case WriteStatus::kQueueFull: return "kQueueFull";
    case WriteStatus::kSerializationError: return "kSerializationError";
    case WriteStatus::kTransportError: return "kTransportError";
    case WriteStatus::kMessageTooLarge: return "kMessageTooLarge";
  }
  return "kUnknown";
}

// 域名留空即默认域；命名域使用按名字派生的一对端口，因此同名的两个实例
// 自然加入同一个发现中心。失败原因（域冲突、地址非法、发现中心不可用）必须
// 打印出来，否则只看到「创建失败」无法定位。
std::shared_ptr<Runtime> Make(const char* domain,
                              std::chrono::milliseconds budget = 2000ms) {
  RuntimeOptions options;
  options.domain = domain;
  options.drain_budget = budget;
  auto result = Runtime::Create(options);
  if (!result) {
    std::fprintf(stderr, "create runtime '%s' failed: %s (%s)\n", domain,
                 firefly::ErrorCodeToString(result.code),
                 result.message.c_str());
    return nullptr;
  }
  return result.value;
}

std::shared_ptr<CalcRequest> AddRequest(int a, int b) {
  auto req = std::make_shared<CalcRequest>();
  req->set_a(a);
  req->set_b(b);
  return req;
}

// 求和 handler。delay_ms 用来制造「排空预算内」与「超出预算」两种情形：
// handler 一旦进入就会跑完，因此关停等待的是 handler 本身而不是它有没有开始。
std::function<firefly::ServiceResult<CalcResponse>(
    const std::shared_ptr<const CalcRequest>&)>
AddHandler(int delay_ms, std::atomic<bool>* entered) {
  return [delay_ms, entered](const std::shared_ptr<const CalcRequest>& req)
             -> firefly::ServiceResult<CalcResponse> {
    if (entered != nullptr) entered->store(true);
    if (delay_ms > 0) std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms));
    auto resp = std::make_shared<CalcResponse>();
    resp->set_sum(req->a() + req->b());
    return {ErrorCode::kOk, resp};
  };
}

// 回调在别的线程跑，等计数而不是 sleep 固定时长。
bool WaitForCount(const std::atomic<int>& count, int at_least, int max_ms = 2000) {
  for (int waited = 0; waited < max_ms; waited += 10) {
    if (count.load() >= at_least) return true;
    std::this_thread::sleep_for(10ms);
  }
  return count.load() >= at_least;
}

bool WaitForFlag(const std::atomic<bool>& flag, int max_ms = 2000) {
  for (int waited = 0; waited < max_ms; waited += 10) {
    if (flag.load()) return true;
    std::this_thread::sleep_for(10ms);
  }
  return flag.load();
}

// ---------- 1. 两个域、两个实例：关停 A 不影响 B ----------
void IndependentInstances() {
  std::printf("[1] two runtimes in two domains\n");
  auto a = Make("firefly-example-a");
  auto b = Make("firefly-example-b");
  if (!a || !b) {
    ++g_failures;
    return;
  }
  Check(a->state() == RuntimeState::kRunning && b->state() == RuntimeState::kRunning,
        "both runtimes start in kRunning");

  // 节点名只在实例内查重，不同实例可以同名。
  auto planner_a = a->CreateNode("planner");
  auto planner_b = b->CreateNode("planner");
  Check(static_cast<bool>(planner_a) && static_cast<bool>(planner_b),
        "same node name is allowed in different runtimes");
  auto node_b1 = b->CreateNode("monitor");
  auto node_b2 = b->CreateNode("sender");
  if (!planner_a || !planner_b || !node_b1 || !node_b2) {
    ++g_failures;
    return;
  }

  // A：一个服务和它的调用方，证明实例内通信是通的。
  auto service_a = planner_a.value->CreateService<CalcRequest, CalcResponse>(
      "example/echo", AddHandler(0, nullptr));
  auto client_a = planner_a.value->CreateClient<CalcRequest, CalcResponse>("example/echo");
  auto writer_a = planner_a.value->CreateWriter<Chatter>("example/a-only");
  if (!service_a || !client_a || !writer_a ||
      !client_a.value->WaitForService(2s)) {
    Check(false, "A prepares its own endpoints");
    ++g_failures;
    return;
  }
  auto resp_a = client_a.value->SendRequest(AddRequest(1, 2), 2s);
  Check(resp_a && resp_a->sum() == 3, "A serves its own request");

  // B：订阅 + 发布。订阅回调拿到计数即可，不参与排空（没有等待方）。
  std::atomic<int> received{0};
  auto reader_b = node_b1.value->CreateReader<Chatter>(
      "example/tick",
      [&received](const firefly::MessageContext&,
                  const std::shared_ptr<const Chatter>&) {
        ++received;
        return firefly::CallbackResult::kOk;
      });
  auto writer_b = node_b2.value->CreateWriter<Chatter>("example/tick");
  if (!reader_b || !writer_b) {
    Check(false, "B prepares pub/sub endpoints");
    ++g_failures;
    return;
  }
  for (int i = 1; i <= 2; ++i) {
    auto msg = std::make_shared<Chatter>();
    msg->set_seq(i);
    msg->set_content("before shutdown");
    writer_b.value->Write(msg);
  }
  Check(WaitForCount(received, 2), "B receives before A stops");

  // 关停 A：只收敛 A 自己的端点与发现租约，进程标志和 B 都不动。
  a->Shutdown(1s);
  Check(a->state() == RuntimeState::kStopped, "A reaches kStopped");
  Check(a->WaitForStoppedFor(0ms), "A reports stopped without waiting");
  Check(firefly::OK(), "process flag is untouched by instance shutdown");
  Check(b->OK(), "B still accepts new work");

  for (int i = 3; i <= 4; ++i) {
    auto msg = std::make_shared<Chatter>();
    msg->set_seq(i);
    msg->set_content("after shutdown");
    writer_b.value->Write(msg);
  }
  Check(WaitForCount(received, 4), "B keeps receiving after A stopped");

  // A 的句柄还活着，但给出确定的答案，不会静默丢帧或无限等待。
  auto late_writer = planner_a.value->CreateWriter<Chatter>("example/late");
  Check(!late_writer && late_writer.code == ErrorCode::kNotReady,
        "A rejects new endpoints after shutdown (kNotReady)");
  auto late_msg = std::make_shared<Chatter>();
  late_msg->set_seq(99);
  const WriteStatus late_write = writer_a.value->Write(late_msg);
  std::printf("  Write after shutdown -> %s\n", WriteStatusName(late_write));
  Check(late_write == WriteStatus::kTransportError,
        "Write after shutdown reports kTransportError");
  auto late_resp = client_a.value->SendRequest(AddRequest(1, 1), 500ms);
  Check(!late_resp && late_resp.code == ErrorCode::kNotReady,
        "SendRequest after shutdown reports kNotReady");

  b->Shutdown(500ms);
  Check(b->state() == RuntimeState::kStopped, "B reaches kStopped");
}

// ---------- 2. 同域排空：在途请求在预算内跑完并回复 ----------
void DrainWithinBudget() {
  std::printf("[2] same domain, drain a running handler\n");
  // 同域意味着共享发现中心（按域名派生同一对端口），关停只波及一侧；
  // 调用方必须放在另一个实例里，否则它会随本实例进入 kStopping 立即被取消。
  auto server = Make("firefly-example-drain", 2000ms);
  auto callers = Make("firefly-example-drain", 2000ms);
  if (!server || !callers) {
    ++g_failures;
    return;
  }
  auto node_s = server->CreateNode("server");
  auto node_c = callers->CreateNode("caller");
  if (!node_s || !node_c) {
    Check(false, "create nodes");
    ++g_failures;
    return;
  }

  std::atomic<bool> entered{false};
  auto service = node_s.value->CreateService<CalcRequest, CalcResponse>(
      "example/slow", AddHandler(300, &entered));
  auto client = node_c.value->CreateClient<CalcRequest, CalcResponse>("example/slow");
  if (!service || !client || !client.value->WaitForService(2s)) {
    Check(false, "prepare service/client in the same domain");
    ++g_failures;
    return;
  }

  firefly::ServiceResult<CalcResponse> result;
  std::thread caller([&] { result = client.value->SendRequest(AddRequest(7, 8), 4s); });
  if (!WaitForFlag(entered)) {
    Check(false, "handler entered");
    caller.join();
    ++g_failures;
    return;
  }

  // 预算给 2s、handler 还要跑 300ms：Shutdown 返回时回复已经发出。
  const auto start = std::chrono::steady_clock::now();
  server->Shutdown(2s);
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
  caller.join();

  std::printf("  Shutdown took %lld ms, state=%s\n",
              static_cast<long long>(elapsed_ms), firefly::ToString(server->state()));
  Check(result && result->sum() == 15, "reply delivered during drain");
  Check(elapsed_ms >= 200, "shutdown waited for the running handler");
  Check(elapsed_ms < 1900, "shutdown finished inside the budget");
  Check(server->state() == RuntimeState::kStopped, "server reaches kStopped");
  Check(callers->state() == RuntimeState::kRunning,
        "same-domain peer keeps running");
  callers->Shutdown(500ms);
}

}  // namespace

int main() {
  IndependentInstances();
  DrainWithinBudget();

  if (g_failures != 0) {
    std::fprintf(stderr, "runtime_domain example: %d check(s) failed\n", g_failures);
    return 1;
  }
  std::printf("runtime_domain example OK\n");
  return 0;
}
