#include "firefly/detail/endpoint_api.h"

#include <atomic>
#include <memory>
#include <string>
#include <utility>

#include "firefly/common/log.h"
#include "core/instance_state.h"
#include "core/injection.h"
#include "core/registry.h"
#include "core/transport.h"

namespace firefly {
namespace detail {
namespace {

struct WriterCore final : WriterHandle {
  WriterCore(std::shared_ptr<IRegistry> reg,
             std::shared_ptr<InstanceState> instance)
      : registry(std::move(reg)), state(std::move(instance)) {}

  ~WriterCore() override {
    // 实例关停的钩子可能已注销并释放 registry；这里只兜正常析构路径。
    if (record_id_ != 0 && registry) {
      registry->Unregister(record_id_);
      record_id_ = 0;
    }
    // 正常销毁时把实例里的端点条目摘掉：否则每次建拆端点都会在实例上留下
    // 一份 std::function 壳子，直到下次关停才回收。
    if (state && hook_token_ != 0) {
      state->UnregisterEndpoint(hook_token_);
      hook_token_ = 0;
    }
  }

  // 实例关停开始：停止受理写入。Write 之后返回 kTransportError。
  void StopAccepting() {
    if (closed_.exchange(true)) return;
    if (publisher) publisher->Close();
  }

  // 排空结束：注销并释放发现资源，让端口能随 Registry 一起释放。
  void ShutdownNow() {
    StopAccepting();
    if (record_id_ != 0 && registry) {
      registry->Unregister(record_id_);
      record_id_ = 0;
    }
    registry.reset();
  }

  ChannelConfig config;
  std::string url;
  // 数据面后端标识：注册打标与 HasReader 过滤都用它。
  std::string backend_;
  EndpointRecordId record_id_ = 0;
  std::unique_ptr<Publisher> publisher;
  std::shared_ptr<IRegistry> registry;
  std::shared_ptr<InstanceState> state;
  // 实例里的端点条目令牌；正常析构时用它注销（0 = 未登记或已注销）。
  InstanceState::RegistrationToken hook_token_ = 0;
  std::atomic<bool> closed_{false};
  std::atomic<std::uint64_t> sent{0};
  std::atomic<std::uint64_t> dropped{0};
  std::atomic<std::uint64_t> oversize{0};
};

}  // namespace

WriteStatus MapSendError(TransferStatus status) noexcept {
  switch (status) {
    case TransferStatus::kOk:
      return WriteStatus::kAccepted;
    case TransferStatus::kWouldBlock:
      return WriteStatus::kQueueFull;
    case TransferStatus::kClosed:
    case TransferStatus::kTimeout:
    case TransferStatus::kIoError:
    case TransferStatus::kInvalidArgument:
      return WriteStatus::kTransportError;
  }
  return WriteStatus::kTransportError;
}

Result<std::shared_ptr<WriterHandle>> CreateWriterCore(
    const ChannelConfig& config, const std::shared_ptr<InjectionContext>& ctx) {
  const std::string where = "CreateWriter[channel='" + config.channel_name + "']: ";
  auto injection = ResolveInjection(ctx);
  auto endpoints = injection->endpoints;
  auto registry = injection->registry;
  auto state = injection->state;

  if (!state->AcceptingWork()) {
    return {nullptr, ErrorCode::kNotReady,
            where + "instance is stopping (shutdown already began)"};
  }

  auto core = std::make_shared<WriterCore>(registry, state);
  core->config = config;
  core->publisher = endpoints->CreatePublisher();
  if (!core->publisher) {
    return {nullptr, ErrorCode::kTransport,
            where + "endpoint create(Publisher) failed"};
  }
  std::string bind_error;
  TransferStatus bound = core->publisher->Bind(&core->url, &bind_error);
  if (bound != TransferStatus::kOk) {
    FY_ERROR("writer[%s]: bind loopback port failed: %s",
             config.channel_name.c_str(),
             bind_error.empty() ? "(no detail)" : bind_error.c_str());
    return {nullptr, ErrorCode::kTransport,
            where + "bind loopback port failed" +
                (bind_error.empty() ? "" : ": " + bind_error)};
  }
  core->backend_ = endpoints->BackendName();
  EndpointRecord record;
  record.kind = RegistryKind::kWriter;
  record.name = config.channel_name;
  record.address = core->url;
  record.backend = core->backend_;
  core->record_id_ = registry->Register(record);
  if (core->record_id_ == 0) {
    core->publisher->Close();
    std::string reason;
    const ErrorCode code = MapRegisterFailure(*registry, &reason);
    return {nullptr, code,
            where + "registry register failed" +
                (reason.empty() ? "" : ": " + reason)};
  }
  FY_INFO("writer[%s] ok at %s", config.channel_name.c_str(), core->url.c_str());
  // 实例关停时先停止受理，排空后再注销并释放发现资源。
  std::weak_ptr<WriterCore> weak = core;
  core->hook_token_ = state->RegisterEndpoint(
      std::weak_ptr<void>(core),
      InstanceState::EndpointHooks{
          [weak]() {
            if (auto self = weak.lock()) self->StopAccepting();
          },
          [weak]() {
            if (auto self = weak.lock()) self->ShutdownNow();
          }});
  return {core, ErrorCode::kOk, ""};
}

bool WriterIsClosed(const WriterHandle* handle) {
  auto* core = static_cast<const WriterCore*>(handle);
  return !core || core->closed_.load(std::memory_order_acquire) || !core->publisher;
}

bool WriterHasReader(const WriterHandle* handle) {
  auto* core = static_cast<const WriterCore*>(handle);
  if (!core || core->closed_.load(std::memory_order_acquire) ||
      !core->publisher || !core->registry) {
    return false;
  }
  // PUB 即使无订阅者也会 send 成功；显式查注册中心以获得 kNoSubscriber。
  return core->registry->Has(RegistryKind::kReader, core->config.channel_name,
                             core->backend_);
}

WriteStatus WriterWriteBytes(WriterHandle* handle, const std::string& bytes) {
  auto* core = static_cast<WriterCore*>(handle);
  if (!core || core->closed_.load(std::memory_order_acquire) || !core->publisher) {
    return WriteStatus::kTransportError;
  }
  // 尺寸检查在应用层、两个后端共用：超限的字节不进入传输层，因此失败原因
  // 对调用方可预判，也不会因后端切换而变成"发出去但对端丢掉"。
  if (bytes.size() > kMaxPayloadBytes) {
    core->oversize.fetch_add(1, std::memory_order_relaxed);
    FY_WARN("writer[%s]: payload %zu bytes > limit %zu, not sent",
            core->config.channel_name.c_str(), bytes.size(), kMaxPayloadBytes);
    return WriteStatus::kMessageTooLarge;
  }
  TransferStatus status = core->publisher->Send(bytes);
  WriteStatus result = MapSendError(status);
  if (result == WriteStatus::kAccepted) {
    core->sent.fetch_add(1, std::memory_order_relaxed);
  } else if (result == WriteStatus::kQueueFull) {
    core->dropped.fetch_add(1, std::memory_order_relaxed);
  }
  if (status != TransferStatus::kOk) {
    FY_WARN("writer[%s]: send status=%d", core->config.channel_name.c_str(),
            static_cast<int>(status));
  }
  return result;
}

EndpointStats WriterStats(const WriterHandle* handle) {
  auto* core = static_cast<const WriterCore*>(handle);
  EndpointStats stats;
  if (!core) return stats;
  stats.sent = core->sent.load(std::memory_order_relaxed);
  stats.dropped = core->dropped.load(std::memory_order_relaxed);
  stats.oversize = core->oversize.load(std::memory_order_relaxed);
  return stats;
}

void WriterShutdown(WriterHandle* handle) {
  auto* core = static_cast<WriterCore*>(handle);
  if (!core) return;
  // 与实例关停走同一条清理路径：停止受理 → 注销记录 → 释放发现资源。
  core->ShutdownNow();
}

}  // namespace detail
}  // namespace firefly
