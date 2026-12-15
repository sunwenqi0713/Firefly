#include "backends/nng/registry_internal.h"

#include <atomic>
#include <cstdint>
#include <vector>

#include "firefly/common/log.h"

namespace firefly {
namespace discovery {

using namespace internal;

namespace {

void PushPipeEvent(Registry::Impl& impl, std::uint32_t pipe, bool removed) {
  const std::uint32_t write =
      impl.pipe_event_write_.load(std::memory_order_relaxed);
  const std::uint32_t read =
      impl.pipe_event_read_.load(std::memory_order_acquire);
  if (write - read >= kPipeEventCapacity) {
    impl.pipe_events_lost_.store(true, std::memory_order_relaxed);
    return;
  }
  PipeEvent& ev = impl.pipe_events_[write % kPipeEventCapacity];
  ev.pipe = pipe;
  ev.removed = removed;
  ev.seq = impl.pipe_event_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
  impl.pipe_event_write_.store(write + 1, std::memory_order_release);
}

bool PopPipeEvent(Registry::Impl& impl, PipeEvent* out) {
  const std::uint32_t read =
      impl.pipe_event_read_.load(std::memory_order_relaxed);
  if (read == impl.pipe_event_write_.load(std::memory_order_acquire)) {
    return false;
  }
  *out = impl.pipe_events_[read % kPipeEventCapacity];
  impl.pipe_event_read_.store(read + 1, std::memory_order_release);
  return true;
}

}  // namespace

namespace internal {

void OnPipeEvent(nng_pipe pipe, nng_pipe_ev ev, void* arg) {
  if (arg == nullptr) return;
  // 只注册 ADD_POST / REM_POST；其它事件不应到达这里。
  if (ev != NNG_PIPE_EV_ADD_POST && ev != NNG_PIPE_EV_REM_POST) return;
  const int id = nng_pipe_id(pipe);
  if (id <= 0) return;  // 无效/已复用句柄：当作没有归属，宁可不回收
  PushPipeEvent(*static_cast<Registry::Impl*>(arg),
                static_cast<std::uint32_t>(id), ev == NNG_PIPE_EV_REM_POST);
}

}  // namespace internal

namespace {

// 回收一条已断开连接的记录。调用前不持锁：内部按 dispatch → data 的固定
// 锁序取锁，广播放到锁外（与原 REG 路径一致）。
void ReclaimConnection(Registry::Impl& impl, std::uint32_t pipe) {
  std::vector<EndpointRecord> taken;
  {
    std::lock_guard<std::mutex> dispatch(impl.dispatch_mutex_);
    {
      std::lock_guard<std::mutex> data(impl.data_mutex_);
      for (const auto& kv : impl.owner_pipe_) {
        if (kv.second != pipe) continue;
        const auto rec = impl.records_.find(kv.first);
        if (rec != impl.records_.end()) taken.push_back(rec->second);
      }
      for (const auto& rec : taken) ApplyLocked(impl, rec, false);
      // 兜底：若 ApplyLocked 走了兼容匹配路径删掉别的 id，这里把残留归属
      // 一并清掉，避免下一轮重复处理同一条连接。
      for (auto it = impl.owner_pipe_.begin(); it != impl.owner_pipe_.end();) {
        if (it->second == pipe) {
          it = impl.owner_pipe_.erase(it);
        } else {
          ++it;
        }
      }
    }
    for (const auto& rec : taken) DispatchLocked(impl, rec.kind, rec.name);
  }
  for (const auto& rec : taken) {
    Broadcast(impl, rec, false);
    impl.reclaimed_.fetch_add(1, std::memory_order_relaxed);
    FY_INFO("registry: reclaimed '%s' from a closed connection",
            rec.name.c_str());
  }
}

}  // namespace

namespace internal {

// 排空连接事件环。ADD 只更新代际，REMOVE 才回收记录。队列溢出时放弃本轮
// 回收：丢失的可能是 REMOVE，而错误的 REMOVE 会删掉活端点的记录。
void ProcessPipeEvents(Registry::Impl& impl) {
  const bool lost = impl.pipe_events_lost_.exchange(false,
                                                    std::memory_order_relaxed);
  std::vector<std::uint32_t> dead;
  for (;;) {
    PipeEvent ev;
    if (!PopPipeEvent(impl, &ev)) break;
    if (!ev.removed) {
      impl.pipe_last_add_seq_[ev.pipe] = ev.seq;
      continue;
    }
    const auto known = impl.pipe_last_add_seq_.find(ev.pipe);
    // 这条 REMOVE 早于同 id 的一次更新 ADD（id 被复用）：属于上一代连接。
    if (known != impl.pipe_last_add_seq_.end() && known->second > ev.seq) {
      continue;
    }
    impl.pipe_last_add_seq_.erase(ev.pipe);
    dead.push_back(ev.pipe);
  }
  if (lost) {
    if (!dead.empty()) {
      FY_WARN("registry: pipe event queue overflow; %zu reclaim(s) skipped",
              dead.size());
    }
    return;
  }
  for (const std::uint32_t pipe : dead) ReclaimConnection(impl, pipe);
}

}  // namespace internal

}  // namespace discovery
}  // namespace firefly
