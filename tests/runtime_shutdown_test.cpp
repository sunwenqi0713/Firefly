// runtime_shutdown_test.cpp：实例级关停与有界排空（ADR-0010 / 计划 3.3）。
//
// 覆盖的契约：
//   1. 关停一个实例不影响另一个实例：后者继续建端点、发现、收发，进程 OK() 不变；
//   2. 已进入 handler 的 RPC 在预算内跑完并回复；
//   3. 预算耗尽时关停按时返回（不等 handler），调用方拿到确定结果；
//   4. 关停期与关停后 New 一律 kNotReady，重复关停幂等且不能延长预算；
//   5. 回调内触发关停不会等自己（不死锁）；
//   6. 关停后可存活句柄的确定答案：Write → kTransportError，SendRequest → kNotReady；
//   7. 实例独享的发现端口在关停后释放，可被下一个实例重新绑定。
#include <atomic>
#include <chrono>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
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

void Expect(bool ok, const char* what, int line) {
  if (ok) return;
  std::fprintf(stderr, "FAIL(line %d): %s\n", line, what);
  ++g_failures;
}

RuntimeOptions Options(int rep_port, int pub_port,
                       std::chrono::milliseconds budget = 2000ms,
                       const std::string& domain = std::string()) {
  RuntimeOptions options;
  options.domain = domain;
  options.discovery_rep_url = "tcp://127.0.0.1:" + std::to_string(rep_port);
  options.discovery_pub_url = "tcp://127.0.0.1:" + std::to_string(pub_port);
  options.drain_budget = budget;
  return options;
}

// 创建实例并在失败时打印诊断信息：Create 的失败原因（域冲突、地址非法、
// 发现中心不可用）对定位用例问题很关键，不能只报"创建失败"。
std::shared_ptr<Runtime> Make(int rep_port, int pub_port,
                              std::chrono::milliseconds budget, int line,
                              const std::string& domain = std::string()) {
  auto result = Runtime::Create(Options(rep_port, pub_port, budget, domain));
  if (!result) {
    std::fprintf(stderr, "FAIL(line %d): create runtime: %s\n", line,
                 result.message.c_str());
    ++g_failures;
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

// 求和 handler；sleep_ms 用来制造"在预算内"与"超出预算"两种情形。
std::function<firefly::ServiceResult<CalcResponse>(
    const std::shared_ptr<const CalcRequest>&)>
SlowAdd(std::chrono::milliseconds delay, std::atomic<bool>* entered) {
  return [delay, entered](const std::shared_ptr<const CalcRequest>& req)
             -> firefly::ServiceResult<CalcResponse> {
    if (entered != nullptr) entered->store(true);
    if (delay.count() > 0) std::this_thread::sleep_for(delay);
    auto resp = std::make_shared<CalcResponse>();
    resp->set_sum(req->a() + req->b());
    return {ErrorCode::kOk, resp};
  };
}

bool WaitFor(const std::atomic<bool>& flag, int max_ms = 3000) {
  for (int waited = 0; waited < max_ms; waited += 10) {
    if (flag.load()) return true;
    std::this_thread::sleep_for(10ms);
  }
  return false;
}

// ---------- 1. 关停 A 不影响 B；进程标志不被污染 ----------
void TestIndependentInstances() {
  // 不同域：各自一对端口、各一张表。同域两个实例会共享发现中心，那是另一个
  // 用例（排空测试）要覆盖的组合。
  auto a = Make(37401, 37402, 2000ms, 10, "indep-a");
  auto b = Make(37403, 37404, 2000ms, 10, "indep-b");
  if (!a || !b) return;
  auto node_a = a->CreateNode("indep_a");
  auto node_b = b->CreateNode("indep_b");
  Expect(static_cast<bool>(node_a) && static_cast<bool>(node_b),
         "same node names are allowed in different instances", 11);
  // 同一实例内仍按名字查重。
  Expect(!b->CreateNode("indep_b"), "duplicate node name inside one instance", 12);

  std::atomic<bool> entered{false};
  auto service = node_b.value->CreateService<CalcRequest, CalcResponse>(
      "indep/svc", SlowAdd(0ms, &entered));
  auto client = node_b.value->CreateClient<CalcRequest, CalcResponse>("indep/svc");
  if (!service || !client) {
    Expect(false, "create service/client on B", 13);
    return;
  }
  Expect(client.value->WaitForService(3s), "B discovers its own service", 14);

  a->Shutdown(1s);
  Expect(a->state() == RuntimeState::kStopped, "A reaches stopped", 15);
  // 关键：实例关停只置实例标志，不置进程标志（ADR-0010 第 9 条）。
  Expect(firefly::OK(), "instance shutdown leaves process flag untouched", 16);

  auto resp = client.value->SendRequest(AddRequest(20, 22), 2s);
  Expect(resp && resp->sum() == 42, "B keeps serving after A stopped", 17);
  auto writer_b = node_b.value->CreateWriter<Chatter>("indep/ch");
  Expect(static_cast<bool>(writer_b), "B can still create endpoints", 18);

  // A 的节点仍存活，但已不能建端点。
  auto writer_a = node_a.value->CreateWriter<Chatter>("indep/ch");
  Expect(!writer_a && writer_a.code == ErrorCode::kNotReady,
         "A rejects new endpoints after shutdown", 19);

  b->Shutdown(1s);
  Expect(b->state() == RuntimeState::kStopped, "B reaches stopped", 20);
}

// ---------- 2. 已进入 handler 的请求在预算内跑完并回复 ----------
void TestDrainRepliesWithinBudget() {
  // 服务端与调用方分属两个实例、同一个域：发现中心共享，关停只波及一侧。
  // 调用方在同实例内时会随实例进入 kStopping 立即拿到 kCancelled（ADR-0010
  // 第 10 条），因此"排空期间回复送达"只能用同域的另一个实例来验证。
  auto server = Make(37411, 37412, 2s, 30, "drain");
  auto callers = Make(37411, 37412, 2s, 30, "drain");
  if (!server || !callers) return;
  auto node = server->CreateNode("drain_node").value;
  auto caller_node = callers->CreateNode("drain_caller").value;
  std::atomic<bool> entered{false};
  auto service = node->CreateService<CalcRequest, CalcResponse>(
      "drain/svc", SlowAdd(300ms, &entered));
  auto client =
      caller_node->CreateClient<CalcRequest, CalcResponse>("drain/svc").value;
  if (!service || !client || !client->WaitForService(3s)) {
    Expect(false, "prepare service/client", 31);
    return;
  }

  firefly::ServiceResult<CalcResponse> result;
  std::thread caller([&] { result = client->SendRequest(AddRequest(7, 8), 4s); });
  if (!WaitFor(entered)) {
    Expect(false, "handler entered", 32);
    caller.join();
    return;
  }

  const auto start = std::chrono::steady_clock::now();
  server->Shutdown(2s);
  const auto elapsed = std::chrono::steady_clock::now() - start;
  caller.join();

  Expect(result && result->sum() == 15, "reply delivered during drain", 33);
  Expect(elapsed >= 200ms, "shutdown waited for the running handler", 34);
  Expect(elapsed < 1900ms, "shutdown finished inside the budget", 35);
  Expect(server->state() == RuntimeState::kStopped, "stopped after drain", 36);
  // 同域的另一个实例不受影响：它自己的发现中心租约还在。
  Expect(callers->state() == RuntimeState::kRunning, "same-domain peer keeps running", 37);
  callers->Shutdown(500ms);
}

// ---------- 3. 预算耗尽：关停不等 handler，调用方拿到确定结果 ----------
void TestBudgetExhausted() {
  auto rt = Make(37421, 37422, 300ms, 40);
  if (!rt) return;
  auto node = rt->CreateNode("budget_node").value;
  std::atomic<bool> entered{false};
  auto service = node->CreateService<CalcRequest, CalcResponse>(
      "budget/svc", SlowAdd(1500ms, &entered));
  auto client = node->CreateClient<CalcRequest, CalcResponse>("budget/svc").value;
  if (!service || !client || !client->WaitForService(3s)) {
    Expect(false, "prepare service/client", 41);
    return;
  }

  firefly::ServiceResult<CalcResponse> result;
  std::thread caller([&] { result = client->SendRequest(AddRequest(1, 2), 4s); });
  if (!WaitFor(entered)) {
    Expect(false, "handler entered", 42);
    caller.join();
    return;
  }

  const auto start = std::chrono::steady_clock::now();
  rt->Shutdown(300ms);
  const auto elapsed = std::chrono::steady_clock::now() - start;

  Expect(elapsed < 1200ms, "shutdown returns without waiting for handler", 43);
  Expect(rt->state() == RuntimeState::kStopped, "stopped at budget end", 44);
  // 同实例的调用方在 kStopping 就以 kCancelled 结束，不等远端。
  caller.join();
  Expect(!result && result.code == ErrorCode::kCancelled,
         "in-flight caller settles as cancelled", 45);
  // 句柄仍存活；析构时 join worker（handler 还在跑），因此这里先给它时间。
  std::this_thread::sleep_for(1200ms);
}

// ---------- 4. 关停期拒绝新建、重复关停幂等且不延长预算 ----------
void TestRejectWhileStopping() {
  auto rt = Make(37431, 37432, 500ms, 50);
  if (!rt) return;
  auto node = rt->CreateNode("reject_node").value;
  rt->Shutdown(500ms);
  Expect(!rt->CreateNode("late_node"), "CreateNode rejected after shutdown", 51);
  auto writer = node->CreateWriter<Chatter>("reject/ch");
  Expect(!writer && writer.code == ErrorCode::kNotReady,
         "CreateWriter rejected after shutdown", 52);
  auto reader = node->CreateReader<Chatter>("reject/ch");
  Expect(!reader && reader.code == ErrorCode::kNotReady,
         "CreateReader rejected after shutdown", 53);
  auto service = node->CreateService<CalcRequest, CalcResponse>(
      "reject/svc", SlowAdd(0ms, nullptr));
  Expect(!service && service.code == ErrorCode::kNotReady,
         "CreateService rejected after shutdown", 54);
  auto client = node->CreateClient<CalcRequest, CalcResponse>("reject/svc");
  Expect(!client && client.code == ErrorCode::kNotReady,
         "CreateClient rejected after shutdown", 55);
  // 重复关停：幂等，且不能用更大的预算把释放推后。
  rt->Shutdown();
  rt->Shutdown(30s);
  Expect(rt->state() == RuntimeState::kStopped, "repeated shutdown is idempotent", 56);
  Expect(rt->WaitForStoppedFor(0ms), "already stopped", 57);
}

// ---------- 5. 回调内触发关停不死锁 ----------
void TestShutdownFromCallback() {
  // 两个实例必须同域：域是发现中心的隔离单位，同域同地址才会共享注册记录，
  // 不同域复用同一对端口会被主实例以「域不匹配」拒绝（从实例退化成拨号失败）。
  auto rt = Make(37441, 37442, 500ms, 60, "callback");
  if (!rt) return;
  auto node = rt->CreateNode("callback_node").value;
  // 调用方放在另一个实例：否则它会被同实例的 RequestStop 立即取消，
  // 观察不到"回复是否发出"。
  auto callers = Make(37441, 37442, 2s, 60, "callback");
  if (!callers) return;
  auto caller_node = callers->CreateNode("callback_caller").value;
  std::atomic<bool> returned{false};
  std::weak_ptr<Runtime> weak = rt;
  auto service = node->CreateService<CalcRequest, CalcResponse>(
      "callback/svc",
      [weak, &returned](const std::shared_ptr<const CalcRequest>& req)
          -> firefly::ServiceResult<CalcResponse> {
        if (auto runtime = weak.lock()) runtime->Shutdown(500ms);
        returned.store(true);
        auto resp = std::make_shared<CalcResponse>();
        resp->set_sum(req->a() + req->b());
        return {ErrorCode::kOk, resp};
      });
  auto client =
      caller_node->CreateClient<CalcRequest, CalcResponse>("callback/svc").value;
  if (!service || !client || !client->WaitForService(3s)) {
    Expect(false, "prepare service/client", 61);
    return;
  }

  const auto start = std::chrono::steady_clock::now();
  auto result = client->SendRequest(AddRequest(3, 4), 800ms);
  const auto elapsed = std::chrono::steady_clock::now() - start;

  // 关停的最后一步（关应答端）会先唤醒调用方，handler 紧接着才从 Shutdown()
  // 返回：这里有几十微秒的固有赛跑，不是死锁。给有界窗口再看结果。
  for (int i = 0; i < 100 && !returned.load(); ++i) {
    std::this_thread::sleep_for(10ms);
  }

  Expect(returned.load(), "handler ran shutdown without deadlock", 62);
  Expect(elapsed < 1500ms, "callback shutdown did not wait for itself", 63);
  Expect(rt->state() == RuntimeState::kStopped, "instance stopped from callback", 64);
  // 回复路径在排空结束时就已关闭，调用方拿到的是确定的失败而不是超时。
  Expect(!result || result.code != ErrorCode::kOk,
         "reply after callback shutdown is not delivered", 65);
  callers->Shutdown(500ms);
}

// ---------- 6. 关停后存活句柄的确定答案 ----------
void TestHandleAfterShutdown() {
  auto rt = Make(37451, 37452, 500ms, 70);
  if (!rt) return;
  auto node = rt->CreateNode("handle_node").value;
  auto writer = node->CreateWriter<Chatter>("handle/ch").value;
  auto client = node->CreateClient<CalcRequest, CalcResponse>("handle/svc").value;
  if (!writer || !client) {
    Expect(false, "prepare endpoints", 71);
    return;
  }
  rt->Shutdown(500ms);

  auto msg = std::make_shared<Chatter>();
  msg->set_seq(1);
  Expect(writer->Write(msg) == WriteStatus::kTransportError,
         "Write after shutdown reports transport error", 72);
  auto result = client->SendRequest(AddRequest(1, 1), 500ms);
  Expect(!result && result.code == ErrorCode::kNotReady,
         "SendRequest after shutdown reports not ready", 73);
  Expect(!writer->HasReader(), "HasReader is false after shutdown", 74);
}

// ---------- 7. 实例独占端口在关停后释放 ----------
void TestPortReleasedAfterShutdown() {
  {
    auto first = Make(37461, 37462, 500ms, 80);
    if (!first) return;
    auto node = first->CreateNode("port_node").value;
    auto writer = node->CreateWriter<Chatter>("port/ch");
    Expect(static_cast<bool>(writer), "first runtime binds its port", 81);
    first->Shutdown(500ms);
  }
  // 同端口立即重建：只有上一个实例真的释放了监听端口，新实例才能成为主实例
  // 并成功登记（若它退化成从实例，注册会因为对端不可达而失败）。
  auto second = Make(37461, 37462, 500ms, 82);
  if (!second) return;
  auto node = second->CreateNode("port_node2").value;
  auto writer = node->CreateWriter<Chatter>("port/ch");
  Expect(static_cast<bool>(writer), "port was released for the next instance", 83);
  second->Shutdown(500ms);
}

}  // namespace

int main() {
  TestIndependentInstances();
  TestDrainRepliesWithinBudget();
  TestBudgetExhausted();
  TestRejectWhileStopping();
  TestShutdownFromCallback();
  TestHandleAfterShutdown();
  TestPortReleasedAfterShutdown();

  if (g_failures != 0) {
    std::fprintf(stderr, "runtime_shutdown_test: %d failure(s)\n", g_failures);
    return 1;
  }
  std::printf("runtime_shutdown_test OK\n");
  return 0;
}
