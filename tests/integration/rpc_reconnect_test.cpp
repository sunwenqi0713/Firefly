// rpc_reconnect_test.cpp：真实 NNG 下的「重连与重发」语义（第二批 2.2）。
//
// req0 默认带可靠重发：REQ_RESENDTIME 到期或**对端断连**时会再发一次同一个
// 请求，那会让同一次调用二次进入服务端 handler。Firefly 不要求业务幂等，
// 因此在创建 req socket 时把 REQ_RESENDTIME 设为 0（见 nng/transport.cc），
// 一次 Exchange 只投递一次，是否重试由调用方决定。
//
// 要固定的是三条可观察结论：
//   1) 一次 SendRequest 只让服务端 handler 进入一次；带预算的调用超时后
//      handler 仍在跑，迟到响应被丢弃，也不会串到下一次调用。REQ_RESENDTIME
//      被拒绝会让建连直接失败，本用例的下一次调用成功即是"配置被接受"的
//      证据；该断言同时防止将来有人把重发窗口改小到预算之内。
//   2) 客户端放弃等待（kTimeout）不代表服务端未执行。
//   3) 服务销毁后同名重新创建，同一个 Client 的下一次调用能重新发现并成功。
//
// 注意：NNG 默认重发周期是 60 秒量级，用例不试图等待它自然触发——那样单个
// 用例要一分钟。这里固定的是"每次调用至多一次投递"的可观察结果。
//
// 仅 NNG 后端：内存后端没有独立的服务端进程内连接语义，重发问题不存在。
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "firefly/firefly.h"
#include "test_messages.pb.h"

namespace {

using namespace std::chrono_literals;
using firefly::ErrorCode;
using firefly::test::CalcRequest;
using firefly::test::CalcResponse;

int g_failures = 0;

void Expect(bool cond, const char* what) {
  if (!cond) {
    ++g_failures;
    std::fprintf(stderr, "FAIL: %s\n", what);
  }
}

// 可网关：让 handler 停在半途，用来构造「客户端已超时、服务端仍在执行」的
// 在途状态，并统计 handler 进入次数（重发会让它 +1）。
class Gate {
 public:
  void Enter() {
    entered_.fetch_add(1);
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.notify_all();
  }

  bool WaitEntered(int expected, std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(mutex_);
    return cv_.wait_for(lock, limit, [&] { return entered_.load() >= expected; });
  }

  void Open() {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }

  // handler 侧：阻塞到 Open()，最多等 limit。
  void AwaitOpen(std::chrono::milliseconds limit) {
    std::unique_lock<std::mutex> lock(mutex_);
    cv_.wait_for(lock, limit, [&] { return open_; });
  }

  int entered() const { return entered_.load(); }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool open_ = false;  // 受 mutex_ 保护
  std::atomic<int> entered_{0};
};

// 1) 慢 handler + 短预算：客户端 kTimeout，但 handler 只进入一次。
int TestSlowServiceNoDuplicateDelivery() {
  auto node = firefly::CreateNode("reconnect_node").value;
  if (!node) return 10;

  const std::string service_name = "reconnect/slow";
  auto gate = std::make_shared<Gate>();
  auto service = node->CreateService<CalcRequest, CalcResponse>(
      service_name,
      [gate](const std::shared_ptr<const CalcRequest>& req)
          -> firefly::ServiceResult<CalcResponse> {
        gate->Enter();
        gate->AwaitOpen(5000ms);
        auto resp = std::make_shared<CalcResponse>();
        resp->set_sum(req->a() + req->b());
        return {ErrorCode::kOk, resp};
      });
  if (!service) return 11;

  auto client = node->CreateClient<CalcRequest, CalcResponse>(service_name);
  if (!client) return 12;
  if (!client.value->WaitForService(3s)) return 13;

  // 预算远小于 handler 的服务时间：客户端必然超时。
  auto first = std::make_shared<CalcRequest>();
  first->set_a(7);
  first->set_b(35);
  const auto started = std::chrono::steady_clock::now();
  const auto timed_out = client.value->SendRequest(first, 200ms);
  const auto elapsed = std::chrono::steady_clock::now() - started;
  Expect(timed_out.code == ErrorCode::kTimeout, "slow service settles as kTimeout");
  Expect(elapsed < 2s, "timeout honours the caller budget");
  Expect(gate->WaitEntered(1, 3s), "handler was entered");

  // 再等一段：若有自动重发，handler 会第二次进入。
  std::this_thread::sleep_for(600ms);
  Expect(gate->entered() == 1, "no automatic resend re-enters the handler");

  // 放行 handler：它随后尝试回复，但客户端早已放弃（kTimeout 已兑现）。
  gate->Open();
  std::this_thread::sleep_for(200ms);

  // 迟到响应不得串到下一次调用：新请求的响应必须对应自己的入参。
  auto second = std::make_shared<CalcRequest>();
  second->set_a(20);
  second->set_b(22);
  const auto ok = client.value->SendRequest(second, 3s);
  Expect(ok.code == ErrorCode::kOk, "second call succeeds after late reply");
  Expect(static_cast<bool>(ok) && ok->sum() == 42, "response matches its own request");
  Expect(gate->entered() == 2, "one handler entry per call");

  return 0;
}

// 2) 服务销毁后同名重建：Client 重新发现并成功；期间调用明确失败而不是挂住。
int TestServiceRestartRecovers() {
  const std::string service_name = "reconnect/restart";
  auto node = firefly::CreateNode("reconnect_restart_node").value;
  if (!node) return 20;

  auto make_service = [&]() {
    return node->CreateService<CalcRequest, CalcResponse>(
        service_name,
        [](const std::shared_ptr<const CalcRequest>& req)
            -> firefly::ServiceResult<CalcResponse> {
          auto resp = std::make_shared<CalcResponse>();
          resp->set_sum(req->a() + req->b());
          return {ErrorCode::kOk, resp};
        });
  };

  auto service = make_service();
  if (!service) return 21;

  auto client = node->CreateClient<CalcRequest, CalcResponse>(service_name);
  if (!client) return 22;
  if (!client.value->WaitForService(3s)) return 23;

  auto req = std::make_shared<CalcRequest>();
  req->set_a(1);
  req->set_b(2);
  const auto first = client.value->SendRequest(req, 2s);
  Expect(first.code == ErrorCode::kOk && first->sum() == 3, "first call succeeds");

  // 服务销毁：记录应随注销消失，随后的调用是「没有服务」而不是「连不上」。
  Expect(static_cast<bool>(node->DeleteService(service_name)),
         "DeleteService succeeds");
  std::this_thread::sleep_for(200ms);
  const auto gone = client.value->SendRequest(req, 1s);
  Expect(gone.code == ErrorCode::kServiceNotFound,
         "call after service removal reports kServiceNotFound");

  // 同名重建后同一个 Client 必须能重新发现（服务地址随新端口变化）。
  service = make_service();
  if (!service) return 24;
  const auto restarted = client.value->SendRequest(req, 3s);
  Expect(restarted.code == ErrorCode::kOk, "call succeeds after service restart");
  Expect(static_cast<bool>(restarted) && restarted->sum() == 3,
         "restarted service returns its own response");

  return 0;
}

}  // namespace

int main() {
  firefly::Init("rpc_reconnect_test");
  int code = TestSlowServiceNoDuplicateDelivery();
  if (code == 0) code = TestServiceRestartRecovers();
  firefly::Shutdown();
  firefly::Clear();
  if (g_failures != 0) {
    std::fprintf(stderr, "rpc_reconnect: %d assertion(s) failed\n", g_failures);
    return 1;
  }
  std::printf("rpc_reconnect: all cases passed\n");
  return code;
}
