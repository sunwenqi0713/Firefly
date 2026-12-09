#include "firefly/detail/endpoint_api.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "firefly/common/log.h"
#include "core/interfaces.h"
#include "core/rpc_frame.h"
#include "core/runtime.h"

namespace firefly {
namespace detail {
namespace {

struct ServiceCore final : ServiceHandle {
  ServiceCore(std::shared_ptr<IRegistry> reg, OnRequestFunc cb)
      : registry(std::move(reg)), on_request(std::move(cb)) {}

  ~ServiceCore() override {
    Shutdown();
    // 兜底：仅当 core 在 worker 线程内析构（回调线程触发停机且外部引用已
    // 全部释放）时线程仍 joinable 且无法 join 自身，detach 避免 terminate。
    // 正常路径 Shutdown 已 join，joinable 为 false，不会走到这里。
    if (worker_.joinable()) worker_.detach();
  }

  void RegisterWaiter(const std::shared_ptr<ServiceCore>& self) {
    std::weak_ptr<ServiceCore> weak(self);
    runtime::ShutdownManager::instance().RegisterCallbackWaiter(
        std::weak_ptr<void>(self), [weak]() {
          if (auto locked = weak.lock()) locked->WaitForCallbacks();
        });
  }

  void WaitForCallbacks() {
    std::unique_lock<std::mutex> lock(callback_mutex_);
    callbacks_cv_.wait(lock, [this] { return in_flight_ == 0; });
  }

  // 应答统一出口：编码好的帧写回原 token，并统计与告警。
  void ReplyFrame(std::unique_ptr<ReplyToken> token, const std::string& frame) {
    const Deadline reply_deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
    TransferStatus send_status =
        responder->Reply(std::move(token), frame, reply_deadline);
    if (send_status == TransferStatus::kOk) {
      sent_count_.fetch_add(1, std::memory_order_relaxed);
    } else {
      FY_WARN("service[%s]: reply: %d", service_name.c_str(),
              static_cast<int>(send_status));
    }
  }

  void WorkerLoop() {
    while (running_.load(std::memory_order_acquire)) {
      // 绝对截止时间每轮重算；适配器内部在每个阻塞点前再重算剩余预算。
      const Deadline deadline =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
      std::string req_bytes;
      std::unique_ptr<ReplyToken> token;
      TransferStatus status = responder->Receive(&req_bytes, &token, deadline);
      if (status == TransferStatus::kTimeout ||
          status == TransferStatus::kWouldBlock) {
        continue;
      }
      if (status == TransferStatus::kClosed) break;
      if (status != TransferStatus::kOk) {
        FY_WARN("service[%s]: recv: %d", service_name.c_str(),
                static_cast<int>(status));
        continue;
      }
      // 请求方向是裸 protobuf 负载。超限时不调用业务回调，但仍用同一 token
      // 应答一个 kMessageTooLarge 的帧：调用方立刻拿到确定结果，不必等到
      // 自己的预算耗尽，也不会把"框架拒收"误当成服务端执行过。
      if (req_bytes.size() > kMaxPayloadBytes) {
        oversize_count_.fetch_add(1, std::memory_order_relaxed);
        FY_WARN("service[%s]: request %zu bytes > limit %zu, not dispatched",
                service_name.c_str(), req_bytes.size(), kMaxPayloadBytes);
        ReplyFrame(std::move(token),
                   EncodeResponse(ErrorCode::kMessageTooLarge, ""));
        continue;
      }
      recv_count_.fetch_add(1, std::memory_order_relaxed);

      ErrorCode code = ErrorCode::kSerialization;
      std::string payload;
      {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        ++in_flight_;
      }
      try {
        payload = on_request(req_bytes, &code);
      } catch (const std::exception& e) {
        FY_ERROR("service[%s]: callback: %s", service_name.c_str(), e.what());
        code = ErrorCode::kServiceFailed;
        payload.clear();
      } catch (...) {
        FY_ERROR("service[%s]: callback threw (non-std exception)",
                 service_name.c_str());
        code = ErrorCode::kServiceFailed;
        payload.clear();
      }
      {
        std::lock_guard<std::mutex> lock(callback_mutex_);
        if (--in_flight_ == 0) callbacks_cv_.notify_all();
      }

      // 帧编码与业务错误码仍由 Core 负责；适配器只发送字节且回传 token。
      // 响应超限时改为回一个不带负载的 kMessageTooLarge 帧：帧头只有 8 字节，
      // 一定能发出去，调用方因此拿到确定原因而不是等到超时。
      if (payload.size() > kMaxPayloadBytes) {
        oversize_count_.fetch_add(1, std::memory_order_relaxed);
        FY_WARN("service[%s]: response %zu bytes > limit %zu, replaced by error",
                service_name.c_str(), payload.size(), kMaxPayloadBytes);
        code = ErrorCode::kMessageTooLarge;
        payload.clear();
      }
      ReplyFrame(std::move(token), EncodeResponse(code, payload));
    }
    FY_INFO("service[%s]: worker exit", service_name.c_str());
  }

  // 幂等：Service::~Service() 显式 Shutdown、全局关停兜底、~ServiceCore()
  // 三条入口都走这里；exchange 保证停止接收/退出 worker/注销只执行一次。
  void Shutdown() {
    if (shutdown_done_.exchange(true)) return;
    running_.store(false, std::memory_order_release);
    if (responder) responder->Close();  // 幂等，跨线程唤醒 Receive
    // 若在 worker 线程内触发（回调里释放最后一个 Service 引用），join 自身
    // 会抛 system_error，WaitForCallbacks 会等当前回调自己返回而自锁。
    // 此时 running_=false 已保证循环在本次回调结束后退出，跳过这两步。
    const bool on_worker = worker_.joinable() &&
                           worker_.get_id() == std::this_thread::get_id();
    if (!on_worker && worker_.joinable()) worker_.join();
    if (record_id_ != 0) {
      registry->Unregister(record_id_);
      record_id_ = 0;
    }
    if (!on_worker) WaitForCallbacks();
    // 自保活引用只在清理完成后释放：确保 join() 期间 worker 线程内的
    // weak.lock() 持有的强引用之外仍有引用，core 不会在 join 过程中析构
    // （否则析构里的 detach 与 join 并发，属未定义行为）。回调线程触发时
    // worker 自己的局部强引用仍会保活到循环退出，之后才在 worker 上析构。
    self_keepalive_.reset();
  }

  std::string node_name;
  std::string service_name;
  std::string url;
  std::shared_ptr<IRegistry> registry;
  // 数据面后端标识：注册打标用（见 G2 契约）。
  std::string backend_;
  EndpointRecordId record_id_ = 0;
  OnRequestFunc on_request;

  std::unique_ptr<RpcResponder> responder;
  // 运行期自保活，由 Shutdown 在 join/等待完成后释放（打破自引用环）。
  std::shared_ptr<ServiceCore> self_keepalive_;
  std::atomic<bool> shutdown_done_{false};
  std::atomic<bool> running_{false};
  std::thread worker_;

  std::mutex callback_mutex_;
  std::condition_variable callbacks_cv_;
  std::size_t in_flight_ = 0;

  std::atomic<std::uint64_t> recv_count_{0};
  std::atomic<std::uint64_t> sent_count_{0};
  std::atomic<std::uint64_t> oversize_count_{0};
};

// 创建期失败回滚：运行期自保活只在所有失败点之后建立；此前失败由 guard
// 调用 Shutdown() 统一回收端点与注册记录，避免 core 自引用泄漏。
struct ServiceCreationGuard {
  std::shared_ptr<ServiceCore> core;
  bool committed = false;
  ~ServiceCreationGuard() {
    if (!committed && core) core->Shutdown();
  }
};

}  // namespace

Result<std::shared_ptr<ServiceHandle>> CreateServiceCore(
    const std::string& node_name, const std::string& service_name,
    OnRequestFunc on_request, const std::shared_ptr<InjectionContext>& ctx) {
  const std::string where = "CreateService[service='" + service_name + "']: ";
  auto injection = ResolveInjection(ctx);
  auto endpoints = injection->endpoints;
  auto registry = injection->registry;

  auto core = std::make_shared<ServiceCore>(registry, std::move(on_request));
  ServiceCreationGuard rollback{core};
  core->node_name = node_name;
  core->service_name = service_name;
  core->responder = endpoints->CreateResponder();
  if (!core->responder) {
    return {nullptr, ErrorCode::kTransport,
            where + "endpoint create(RpcResponder) failed"};
  }
  std::string bind_error;
  TransferStatus bound = core->responder->Bind(&core->url, &bind_error);
  if (bound != TransferStatus::kOk) {
    FY_ERROR("service[%s]: bind loopback port failed: %s", service_name.c_str(),
             bind_error.empty() ? "(no detail)" : bind_error.c_str());
    return {nullptr, ErrorCode::kTransport,
            where + "bind loopback port failed" +
                (bind_error.empty() ? "" : ": " + bind_error)};
  }
  core->backend_ = endpoints->BackendName();
  EndpointRecord record;
  record.kind = RegistryKind::kService;
  record.name = service_name;
  record.address = core->url;
  record.backend = core->backend_;
  core->record_id_ = registry->Register(record);
  if (core->record_id_ == 0) {
    return {nullptr, ErrorCode::kTransport,
            where + "registry register failed"};
  }
  core->running_.store(true, std::memory_order_release);
  // 工作线程只持有 weak_ptr：Service 释放最后一个外部 shared_ptr 时，core
  // 能正常析构并在 ~ServiceCore() 中 join 线程、注销服务（修复自引用环）。
  std::weak_ptr<ServiceCore> weak = core;
  core->worker_ = std::thread([weak]() {
    if (auto self = weak.lock()) self->WorkerLoop();
  });
  // worker 已启动且所有失败点已过，才交接运行期所有权。
  core->self_keepalive_ = core;
  rollback.committed = true;
  core->RegisterWaiter(core);
  FY_INFO("service[%s] ok at %s", service_name.c_str(), core->url.c_str());
  return {core, ErrorCode::kOk, ""};
}

void ServiceShutdownCore(ServiceHandle* handle) {
  auto* core = static_cast<ServiceCore*>(handle);
  if (core) core->Shutdown();
}

EndpointStats ServiceStats(const ServiceHandle* handle) {
  EndpointStats stats;
  auto* core = static_cast<const ServiceCore*>(handle);
  if (!core) return stats;
  stats.recv = core->recv_count_.load(std::memory_order_relaxed);
  stats.sent = core->sent_count_.load(std::memory_order_relaxed);
  stats.oversize = core->oversize_count_.load(std::memory_order_relaxed);
  return stats;
}

}  // namespace detail
}  // namespace firefly
