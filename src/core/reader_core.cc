#include "firefly/detail/endpoint_api.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "firefly/common/log.h"
#include "core/instance_state.h"
#include "core/injection.h"
#include "core/registry.h"
#include "core/transport.h"
#include "core/shutdown_manager.h"

namespace firefly {
namespace detail {
namespace {

struct ReaderCore final : ReaderHandle {
  ReaderCore(std::shared_ptr<IRegistry> reg, std::shared_ptr<InstanceState> st,
             OnBytesFunc cb)
      : registry(std::move(reg)), state(std::move(st)), on_bytes(std::move(cb)) {}

  ~ReaderCore() override {
    Shutdown();
    // 兜底：仅当 core 在收线程内析构（回调触发停机且外部引用已全部释放）
    // 时线程仍 joinable 且无法 join 自身，detach 避免 terminate。
    if (recv_thread_.joinable()) recv_thread_.detach();
    // 正常销毁时摘掉实例上的登记：不摘的话反复建拆订阅者会让端点条目与
    // 回调等待点一直堆到下次关停。
    if (state) {
      if (hook_token_ != 0) state->UnregisterEndpoint(hook_token_);
      if (waiter_token_ != 0) state->UnregisterCallbackWaiter(waiter_token_);
    }
  }

  // 登记到实例的等待点：实例排空时按截止时间等待订阅回调返回。
  // 订阅者不是 drainable——没有调用方在等回复，不能为它延长关停。
  void RegisterWaiter(const std::shared_ptr<ReaderCore>& self) {
    if (!state) return;
    std::weak_ptr<ReaderCore> weak(self);
    waiter_token_ = state->RegisterCallbackWaiter(
        std::weak_ptr<void>(self),
        [weak](InstanceDeadline deadline) {
          if (auto locked = weak.lock()) locked->WaitForCallbacksUntil(deadline);
        },
        /*drainable=*/false);
  }

  void WaitForCallbacksUntil(InstanceDeadline deadline) {
    std::unique_lock<std::mutex> lock(callback_mutex_);
    callbacks_cv_.wait_until(lock, deadline,
                             [this] { return in_flight_ == 0; });
  }

  // 请求停止：幂等，不 join、不等待回调，可从任意线程（含回调线程）调用。
  void RequestStop() {
    if (stop_requested_.exchange(true)) return;
    running_.store(false, std::memory_order_release);
    if (subscriber) subscriber->Close();  // 唤醒阻塞 Receive
  }

  // 幂等清理：退订、注销、释放发现资源。收线程退出后与外部 Shutdown 都会走到。
  void Finish() {
    {
      std::lock_guard<std::mutex> lock(finish_mutex_);
      if (finished_) return;
      finished_ = true;
    }
    if (watch_id_ != 0) {
      registry->Unwatch(watch_id_);
      watch_id_ = 0;
    }
    if (record_id_ != 0) {
      registry->Unregister(record_id_);
      record_id_ = 0;
    }
    // 释放发现资源：最后一个端点放手后 Registry 才能停、端口才能被别的进程接任。
    registry.reset();
  }

  void UpdatePublishers(const std::vector<EndpointRecord>& snapshot) {
    std::vector<std::string> addresses;
    for (const auto& rec : snapshot) {
      if (!rec.address.empty()) addresses.push_back(rec.address);
    }
    TransferStatus r = subscriber->UpdatePublishers(addresses);
    if (r != TransferStatus::kOk) {
      FY_WARN("reader[%s]: update publishers: %d", config.channel_name.c_str(),
              static_cast<int>(r));
    }
  }

  void RecvLoop() {
    while (running_.load(std::memory_order_acquire) && AcceptingWork()) {
      // 绝对截止时间由本轮阻塞开始时确定；适配器内部每次轮询都重算剩余。
      const Deadline deadline =
          std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
      std::string bytes;
      TransferStatus status = subscriber->Receive(&bytes, deadline);
      if (status == TransferStatus::kTimeout ||
          status == TransferStatus::kWouldBlock) {
        continue;
      }
      if (status == TransferStatus::kClosed) break;
      if (status != TransferStatus::kOk) {
        FY_WARN("reader[%s]: recv: %d", config.channel_name.c_str(),
                static_cast<int>(status));
        continue;
      }
      // 尺寸守卫在计数之前：超限帧不交给回调、不进缓存，也不计入 recv。
      // NNG 后端在传输层就用 RECVMAXSZ 挡掉了超额帧（本进程看不到、不计数），
      // 这一层保证的是后端无关的同一契约：内存后端、测试替身以及任何未来
      // 后端送来的超额帧都在这里被拦下。
      if (bytes.size() > kMaxPayloadBytes) {
        oversize_count_.fetch_add(1, std::memory_order_relaxed);
        FY_WARN("reader[%s]: frame %zu bytes > limit %zu, dropped",
                config.channel_name.c_str(), bytes.size(), kMaxPayloadBytes);
        continue;
      }
      received_.store(true, std::memory_order_relaxed);
      last_recv_sec_.store(NowSec(), std::memory_order_relaxed);
      recv_count_.fetch_add(1, std::memory_order_relaxed);

      MessageContext ctx;
      ctx.channel = config.channel_name;
      ctx.sequence = sequence_++;  // 仅本 Reader、从 1 递增
      ctx.receive_time = std::chrono::steady_clock::now();

      if (on_bytes) {
        {
          std::lock_guard<std::mutex> lock(callback_mutex_);
          ++in_flight_;
        }
        // 标记「当前线程在该实例的回调里」：回调内触发关停时不能等待自己。
        InstanceState::CallbackScope callback_scope(state.get());
        try {
          CallbackResult result = on_bytes(ctx, bytes);
          if (result == CallbackResult::kDropped) {
            dropped_count_.fetch_add(1, std::memory_order_relaxed);
          }
        } catch (const std::exception& e) {
          // 回调异常不传播，记录 what() 与 channel。
          FY_ERROR("reader[%s]: callback threw: %s",
                   config.channel_name.c_str(), e.what());
        } catch (...) {
          FY_ERROR("reader[%s]: callback threw (non-std exception)",
                   config.channel_name.c_str());
        }
        {
          std::lock_guard<std::mutex> lock(callback_mutex_);
          if (--in_flight_ == 0) callbacks_cv_.notify_all();
        }
        continue;  // 回调模式不缓存
      }

      // Observe 模式：实时深度由 qos_profile.depth 决定。
      std::lock_guard<std::mutex> lock(queue_mutex_);
      std::uint32_t depth = history_depth_.load(std::memory_order_relaxed);
      if (depth == 0) depth = 1;
      while (queue_.size() >= depth) {
        queue_.pop_front();
        evicted_count_.fetch_add(1, std::memory_order_relaxed);
      }
      queue_.push_back(std::move(bytes));
    }
    FY_INFO("reader[%s]: recv loop exit", config.channel_name.c_str());
    // 收线程自己收尾，实例关停路径因此不必等它（join 会连带等待卡住的回调）。
    Finish();
    // 最后一句：此后不再访问成员。若外部引用已全部释放，core 在此析构，
    // 析构里的 detach 针对的就是本线程，安全。
    self_keepalive_.reset();
  }

  // 完整关停：停止接收 → 唤醒 → join（回调线程内跳过 self-join）→ 清理 →
  // 等待在途回调 → 释放自保活。用户显式 Shutdown 与析构走这条路径。
  void Shutdown() {
    RequestStop();
    const bool on_recv = recv_thread_.joinable() &&
                         recv_thread_.get_id() == std::this_thread::get_id();
    if (!on_recv && recv_thread_.joinable()) recv_thread_.join();
    Finish();
    if (!on_recv) WaitForCallbacks();
    self_keepalive_.reset();
  }

  bool AcceptingWork() const {
    return !state || state->AcceptingWork();
  }

  void WaitForCallbacks() {
    std::unique_lock<std::mutex> lock(callback_mutex_);
    callbacks_cv_.wait(lock, [this] { return in_flight_ == 0; });
  }

  static double NowSec() {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
  }

  ReaderConfig config;
  std::shared_ptr<IRegistry> registry;
  // 所属实例：关停阶段门控与回调等待点都用它。
  std::shared_ptr<InstanceState> state;
  // 实例上的登记令牌（0 = 未登记或已注销）。
  InstanceState::RegistrationToken hook_token_ = 0;
  InstanceState::RegistrationToken waiter_token_ = 0;
  // 数据面后端标识：注册打标与 Watch/Has 过滤都用它。
  std::string backend_;
  OnBytesFunc on_bytes;

  std::unique_ptr<Subscriber> subscriber;
  // 运行期自保活，由收线程退出或 Shutdown 在 join/等待完成后释放。
  std::shared_ptr<ReaderCore> self_keepalive_;
  int watch_id_ = 0;
  EndpointRecordId record_id_ = 0;

  std::atomic<bool> stop_requested_{false};
  std::atomic<bool> running_{false};
  std::mutex finish_mutex_;
  bool finished_ = false;  // 受 finish_mutex_ 保护
  std::thread recv_thread_;
  std::uint64_t sequence_ = 1;  // 只由收线程访问

  mutable std::mutex queue_mutex_;
  std::deque<std::string> queue_;
  std::atomic<bool> received_{false};
  std::atomic<double> last_recv_sec_{-1.0};
  std::atomic<std::uint32_t> history_depth_{1};

  std::mutex callback_mutex_;
  std::condition_variable callbacks_cv_;
  std::size_t in_flight_ = 0;

  std::atomic<std::uint64_t> recv_count_{0};
  std::atomic<std::uint64_t> dropped_count_{0};
  std::atomic<std::uint64_t> oversize_count_{0};
  std::atomic<std::uint64_t> evicted_count_{0};
};

// 创建期的失败回滚 guard：self_keepalive_ 属于"运行期"所有权，只在所有
// 可能失败的步骤都成功、收线程已启动之后才建立。此前任何失败由 guard 调用
// Shutdown() 统一回收（关端点/注销/退订），避免 core 因自引用泄漏。
struct ReaderCreationGuard {
  std::shared_ptr<ReaderCore> core;
  bool committed = false;
  ~ReaderCreationGuard() {
    if (!committed && core) core->Shutdown();
  }
};

}  // namespace

Result<std::shared_ptr<ReaderHandle>> CreateReaderCore(
    const ReaderConfig& config, OnBytesFunc on_bytes,
    const std::shared_ptr<InjectionContext>& ctx) {
  const std::string where = "CreateReader[channel='" + config.channel_name + "']: ";
  auto injection = ResolveInjection(ctx);
  auto endpoints = injection->endpoints;
  auto registry = injection->registry;
  auto state = injection->state;

  if (!state->AcceptingWork()) {
    return {nullptr, ErrorCode::kNotReady,
            where + "instance is stopping (shutdown already began)"};
  }

  auto core = std::make_shared<ReaderCore>(registry, state, std::move(on_bytes));
  ReaderCreationGuard rollback{core};
  core->config = config;
  // 生效深度与 recv 循环用的值保持一致：0 视作 1（Node::CreateReader 会先拒 0，
  // 直接构造端点的路径也不能让 history_capacity 报出一个不生效的 0）。
  core->history_depth_.store(config.qos_profile.depth == 0 ? 1
                                                            : config.qos_profile.depth,
                             std::memory_order_relaxed);

  core->subscriber = endpoints->CreateSubscriber();
  if (!core->subscriber) {
    return {nullptr, ErrorCode::kTransport,
            where + "endpoint create(Subscriber) failed"};
  }

  // Reader 无监听地址也独立登记；id 由 Registry 分配，注销只认 id。
  core->backend_ = endpoints->BackendName();
  EndpointRecord record;
  record.kind = RegistryKind::kReader;
  record.name = config.channel_name;
  record.backend = core->backend_;
  core->record_id_ = registry->Register(record);
  if (core->record_id_ == 0) {
    std::string reason;
    const ErrorCode code = MapRegisterFailure(*registry, &reason);
    return {nullptr, code,
            where + "registry register failed" +
                (reason.empty() ? "" : ": " + reason)};
  }

  // Watch 先回传当前一致快照，再派发后续增删；地址集合交给适配器去重建连。
  core->watch_id_ = registry->Watch(
      RegistryKind::kWriter, config.channel_name, core->backend_,
      [weak = std::weak_ptr<ReaderCore>(core)](
          const std::vector<EndpointRecord>& snapshot) {
        auto self = weak.lock();
        if (!self || self->stop_requested_.load(std::memory_order_acquire)) return;
        self->UpdatePublishers(snapshot);
      });
  if (core->watch_id_ == 0) {
    return {nullptr, ErrorCode::kTransport, where + "registry watch failed"};
  }

  core->running_.store(true, std::memory_order_release);
  // 收线程只持有 weak_ptr：释放最后一个外部 shared_ptr 时 core 能析构，
  // ~ReaderCore() 中 join 收线程并注销（修复自引用环）。
  std::weak_ptr<ReaderCore> weak = core;
  core->recv_thread_ = std::thread([weak]() {
    if (auto self = weak.lock()) self->RecvLoop();
  });
  // 线程已启动，所有失败点已过：此时才建立运行期自保活并交接所有权。
  core->self_keepalive_ = core;
  rollback.committed = true;
  core->RegisterWaiter(core);
  // 实例关停：先停止接收（不 join），清理由收线程退出时完成。排空阶段不等
  // 订阅回调——它没有等待方，为它延长关停只会拖慢别人的退场。
  core->hook_token_ = state->RegisterEndpoint(
      std::weak_ptr<void>(core),
      InstanceState::EndpointHooks{
          [weak]() {
            if (auto self = weak.lock()) self->RequestStop();
          },
          [weak]() {
            if (auto self = weak.lock()) self->RequestStop();
          }});
  FY_INFO("reader[%s] ok", config.channel_name.c_str());
  return {core, ErrorCode::kOk, ""};
}

void ReaderShutdownCore(ReaderHandle* handle) {
  auto* core = static_cast<ReaderCore*>(handle);
  if (core) core->Shutdown();
}

void ReaderWaitForCallbacks(ReaderHandle* handle) {
  auto* core = static_cast<ReaderCore*>(handle);
  if (core) core->WaitForCallbacks();
}

void ReaderClearData(ReaderHandle* handle) {
  auto* core = static_cast<ReaderCore*>(handle);
  if (!core) return;
  std::lock_guard<std::mutex> lock(core->queue_mutex_);
  core->queue_.clear();
}

bool ReaderEmpty(const ReaderHandle* handle) {
  auto* core = static_cast<const ReaderCore*>(handle);
  if (!core) return true;
  std::lock_guard<std::mutex> lock(core->queue_mutex_);
  return core->queue_.empty();
}

bool ReaderHasReceived(const ReaderHandle* handle) {
  auto* core = static_cast<const ReaderCore*>(handle);
  return core && core->received_.load(std::memory_order_relaxed);
}

double ReaderGetDelaySec(const ReaderHandle* handle) {
  auto* core = static_cast<const ReaderCore*>(handle);
  if (!core || !core->received_.load(std::memory_order_relaxed)) return -1.0;
  double last = core->last_recv_sec_.load(std::memory_order_relaxed);
  if (last < 0) return -1.0;
  return ReaderCore::NowSec() - last;
}

std::vector<std::string> ReaderGetAllBytes(const ReaderHandle* handle) {
  std::vector<std::string> out;
  auto* core = static_cast<const ReaderCore*>(handle);
  if (!core) return out;
  std::lock_guard<std::mutex> lock(core->queue_mutex_);
  out.assign(core->queue_.begin(), core->queue_.end());
  return out;
}

void ReaderSetHistoryDepth(ReaderHandle* handle, std::uint32_t depth) {
  auto* core = static_cast<ReaderCore*>(handle);
  if (!core) return;
  if (depth == 0) depth = 1;
  core->history_depth_.store(depth, std::memory_order_relaxed);
  std::lock_guard<std::mutex> lock(core->queue_mutex_);
  while (core->queue_.size() > depth) {
    core->queue_.pop_front();
    core->evicted_count_.fetch_add(1, std::memory_order_relaxed);
  }
}

std::uint32_t ReaderGetHistoryDepth(const ReaderHandle* handle) {
  auto* core = static_cast<const ReaderCore*>(handle);
  return core ? core->history_depth_.load(std::memory_order_relaxed) : 0;
}

bool ReaderHasWriter(const ReaderHandle* handle) {
  auto* core = static_cast<const ReaderCore*>(handle);
  if (!core) return false;
  return core->registry->Has(RegistryKind::kWriter, core->config.channel_name,
                             core->backend_);
}

EndpointStats ReaderStats(const ReaderHandle* handle) {
  EndpointStats stats;
  auto* core = static_cast<const ReaderCore*>(handle);
  if (!core) return stats;
  stats.recv = core->recv_count_.load(std::memory_order_relaxed);
  stats.dropped = core->dropped_count_.load(std::memory_order_relaxed);
  stats.oversize = core->oversize_count_.load(std::memory_order_relaxed);
  stats.evicted = core->evicted_count_.load(std::memory_order_relaxed);
  stats.history_capacity =
      core->history_depth_.load(std::memory_order_relaxed);
  {
    std::lock_guard<std::mutex> lock(core->queue_mutex_);
    stats.queue_depth = static_cast<std::uint64_t>(core->queue_.size());
  }
  return stats;
}

}  // namespace detail
}  // namespace firefly
