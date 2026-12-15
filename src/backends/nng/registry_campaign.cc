#include "backends/nng/registry_internal.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <sstream>
#include <thread>
#include <vector>

#include "core/shutdown_manager.h"
#include "firefly/common/log.h"

namespace firefly {
namespace discovery {

using namespace internal;

namespace {

// 从实例的失联检测与竞选（2.1）参数。
constexpr auto kProbeInterval = std::chrono::milliseconds(1000);
constexpr auto kProbeBudget = std::chrono::milliseconds(500);
constexpr int kFailedProbesBeforeCampaign = 3;
constexpr auto kCampaignBackoffMax = std::chrono::milliseconds(8000);
// 从实例定期把自己的注册重发给当前主实例：兜底"广播丢失且主实例换代快到
// 探活没察觉"的情况。正常路径由探活恢复即时触发，这一条只是保险。
constexpr auto kResyncInterval = std::chrono::seconds(30);

// 可被关停立刻打断的睡眠：Stop() 会 join 竞选线程，若这里整段睡满退避
// （最长 8s）会让关停卡住，所以按 100ms 切片检查开关。
bool CampaignSleep(Registry::Impl& impl,
                   std::chrono::milliseconds total) {
  const auto deadline = std::chrono::steady_clock::now() + total;
  while (std::chrono::steady_clock::now() < deadline) {
    if (!impl.sub_running_.load()) return false;
    const auto remain = std::chrono::duration_cast<std::chrono::milliseconds>(
        deadline - std::chrono::steady_clock::now());
    if (remain.count() <= 0) break;
    std::this_thread::sleep_for(std::min(std::chrono::milliseconds(100),
                                         remain));
  }
  return impl.sub_running_.load();
}

}  // namespace

// 把本进程登记过的记录重新发给当前主实例。触发点有两处：探活从失败恢复
// 到成功（主实例可能已经换代），以及每 30s 的兜底。
// REG 带原 id，主实例侧"同 id 同内容"是空操作，因此可以安全地重复执行；
// 主实例若已换代，这些记录会被它落表并广播给其他从实例。
void Registry::ResyncLocalRecords() {
  if (impl_->primary) return;
  std::vector<EndpointRecord> local;
  {
    std::lock_guard<std::mutex> data(impl_->data_mutex_);
    local.reserve(impl_->local_ids_.size());
    for (const auto id : impl_->local_ids_) {
      const auto it = impl_->records_.find(id);
      if (it != impl_->records_.end()) local.push_back(it->second);
    }
  }
  if (local.empty()) return;

  std::uint64_t sent = 0;
  for (const auto& rec : local) {
    std::ostringstream line;
    line << "REG\t" << KindToString(rec.kind) << '\t' << rec.name << '\t'
         << rec.address << '\t' << rec.id << '\t' << rec.backend;
    if (RemoteRequest(*impl_, line.str()).empty()) {
      // 主实例又不可达：本轮到此为止，下一轮恢复后重新补。
      FY_WARN("registry: resync interrupted after %llu record(s)",
              static_cast<unsigned long long>(sent));
      return;
    }
    ++sent;
  }
  impl_->replayed_.fetch_add(sent, std::memory_order_relaxed);
  FY_INFO("registry: resynced %llu local record(s) to the primary",
          static_cast<unsigned long long>(sent));
}

// 探活只看"主实例能否应答一个查询"：连续 kFailedProbesBeforeCampaign 轮
// 不可达才竞选，避免一次抖动就去抢端口。
//
// 为什么不需要 epoch/租约：rep 端点在同一端口上独占，同一时刻只有一个进程
// 能 listen 成功。因此"listen 成功"本身就是唯一且单调的当选凭据；旧主实例
// 若还活着，端口不会释放，竞选只会一直拿到 EADDRINUSE。
void Registry::RunCampaignLoop() {
  int failures = 0;
  bool dirty = false;
  std::chrono::milliseconds backoff{0};
  auto next_resync = std::chrono::steady_clock::now() + kResyncInterval;
  while (impl_->sub_running_.load() &&
         !runtime::ShutdownManager::instance().IsShutdown()) {
    if (!CampaignSleep(*impl_, kProbeInterval)) return;

    if (std::chrono::steady_clock::now() >= next_resync) {
      next_resync = std::chrono::steady_clock::now() + kResyncInterval;
      ResyncLocalRecords();
    }

    std::vector<EndpointRecord> ignored;
    const RemoteStatus status =
        QueryRemote(*impl_, RegistryKind::kWriter, kProbeName, std::string(),
                    std::chrono::steady_clock::now() + kProbeBudget, &ignored);
    if (status == RemoteStatus::kOk) {
      failures = 0;
      if (dirty) {
        // 失败过又恢复：主实例可能已经换代，把自己的记录补给它。
        dirty = false;
        ResyncLocalRecords();
      }
      continue;
    }
    dirty = true;
    impl_->probe_failed_.fetch_add(1, std::memory_order_relaxed);
    if (++failures < kFailedProbesBeforeCampaign) continue;

    FY_WARN("registry: lost primary after %d failed probes", failures);
    // 与 Stop() 串行：竞选过程中被 Clear 掉时不能半途改角色。
    std::lock_guard<std::mutex> lock(impl_->start_mutex_);
    if (!impl_->sub_running_.load()) return;
    switch (StartAsPrimaryLocked()) {
      case RoleResult::kPrimary: {
        // 端口已归本进程，再停从实例端点。两个线程各有开关，这里不会
        // 误清主实例 REP 线程的条件。
        StopFollowerLocked();
        const auto total =
            impl_->elections_.fetch_add(1, std::memory_order_relaxed) + 1;
        FY_INFO("registry: became primary (elections=%llu)",
                static_cast<unsigned long long>(total));
        return;
      }
      case RoleResult::kFailed:
        FY_ERROR("registry: campaign failed to bind %s",
                 impl_->rep_url.c_str());
        failures = 0;
        break;
      case RoleResult::kAddressInUse: {
        failures = 0;
        backoff = backoff.count() == 0
                      ? std::chrono::milliseconds(1000)
                      : std::min(backoff * 2, kCampaignBackoffMax);
        FY_WARN("registry: campaign lost (port busy), retry in %lldms",
                static_cast<long long>(backoff.count()));
        break;
      }
    }
    if (!CampaignSleep(*impl_, backoff)) return;
  }
}

// 退出从实例角色：先关 socket 唤醒阻塞在 recv 的 SUB 线程，再 join。
// 幂等；只由竞选线程在抢到端口之后调用。
void Registry::StopFollowerLocked() {
  impl_->sub_running_.store(false);
  CloseSocket(impl_->sub_sock_);
  if (impl_->sub_thread_.joinable()) {
    if (impl_->sub_thread_.get_id() == std::this_thread::get_id()) {
      impl_->sub_thread_.detach();
    } else {
      impl_->sub_thread_.join();
    }
  }
  CloseSocket(impl_->req_sock_);
}

}  // namespace discovery
}  // namespace firefly
