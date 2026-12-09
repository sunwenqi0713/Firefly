#include "core/backend_access.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "firefly/common/log.h"

namespace firefly {
namespace detail {
namespace {

struct WatchEntry {
  int id;
  RegistryKind kind;
  std::string name;
  std::string backend;  // 空串表示不过滤；非空时只回传该后端的记录
  WatchCallback cb;
};

// 订阅者视角：backend 为空返回全集，否则只保留该后端的记录。
std::vector<EndpointRecord> ViewFor(const std::vector<EndpointRecord>& all,
                                    const std::string& backend) {
  if (backend.empty()) return all;
  std::vector<EndpointRecord> out;
  for (const auto& rec : all) {
    if (rec.backend == backend) out.push_back(rec);
  }
  return out;
}

std::string Key(RegistryKind kind, const std::string& name) {
  switch (kind) {
    case RegistryKind::kWriter:
      return "writer\t" + name;
    case RegistryKind::kReader:
      return "reader\t" + name;
    case RegistryKind::kService:
      return "service\t" + name;
  }
  return "unknown\t" + name;
}

class MemoryRegistry final : public IRegistry {
 public:
  EndpointRecordId Register(const EndpointRecord& in) override {
    EndpointRecord rec = in;
    std::vector<WatchEntry> watchers;
    std::vector<EndpointRecord> snapshot;
    {
      std::lock_guard<std::mutex> dispatch(dispatch_mutex_);
      {
        std::lock_guard<std::mutex> data(data_mutex_);
        if (rec.id == 0 || records_.count(rec.id) != 0) {
          rec.id = next_id_++;
        }
        if (rec.backend.empty()) rec.backend = "memory";
        records_[rec.id] = rec;
        by_key_[Key(rec.kind, rec.name)].insert(rec.id);
        registered_.fetch_add(1, std::memory_order_relaxed);
        snapshot = SnapshotLocked(rec.kind, rec.name);
      }
      watchers = WatchersLocked(rec.kind, rec.name);
      Dispatch(watchers, snapshot);
    }
    return rec.id;
  }

  bool Unregister(EndpointRecordId id) override {
    if (id == 0) return true;
    std::vector<WatchEntry> watchers;
    std::vector<EndpointRecord> snapshot;
    RegistryKind kind = RegistryKind::kWriter;
    std::string name;
    {
      std::lock_guard<std::mutex> dispatch(dispatch_mutex_);
      {
        std::lock_guard<std::mutex> data(data_mutex_);
        auto it = records_.find(id);
        if (it == records_.end()) return true;  // Clear 后迟到注销 no-op
        kind = it->second.kind;
        name = it->second.name;
        records_.erase(it);
        auto kit = by_key_.find(Key(kind, name));
        if (kit != by_key_.end()) {
          kit->second.erase(id);
          if (kit->second.empty()) by_key_.erase(kit);
        }
        unregistered_.fetch_add(1, std::memory_order_relaxed);
        snapshot = SnapshotLocked(kind, name);
      }
      watchers = WatchersLocked(kind, name);
    }
    Dispatch(watchers, snapshot);
    return true;
  }

  QueryResult Query(RegistryKind kind, const std::string& name,
                    const std::string& backend, Deadline deadline) override {
    if (std::chrono::steady_clock::now() >= deadline) {
      query_failed_.fetch_add(1, std::memory_order_relaxed);
      return {QueryStatus::kTimeout, {}};
    }
    std::lock_guard<std::mutex> data(data_mutex_);
    // 取锁等待也可能吞掉预算：拿到锁后按同一 deadline 复核一次。
    if (std::chrono::steady_clock::now() >= deadline) {
      query_failed_.fetch_add(1, std::memory_order_relaxed);
      return {QueryStatus::kTimeout, {}};
    }
    query_ok_.fetch_add(1, std::memory_order_relaxed);
    return {QueryStatus::kOk, ViewFor(SnapshotLocked(kind, name), backend)};
  }

  bool Has(RegistryKind kind, const std::string& name,
           const std::string& backend) override {
    std::lock_guard<std::mutex> data(data_mutex_);
    return !ViewFor(SnapshotLocked(kind, name), backend).empty();
  }

  int Watch(RegistryKind kind, const std::string& name,
            const std::string& backend, WatchCallback&& cb) override {
    std::vector<EndpointRecord> snapshot;
    std::vector<WatchEntry> self;
    int watch_id = 0;
    {
      std::lock_guard<std::mutex> dispatch(dispatch_mutex_);
      {
        std::lock_guard<std::mutex> sub(sub_mutex_);
        watch_id = next_watch_id_++;
        watches_.push_back(
            WatchEntry{watch_id, kind, name, backend, std::move(cb)});
        self.push_back(watches_.back());
      }
      {
        std::lock_guard<std::mutex> data(data_mutex_);
        snapshot = SnapshotLocked(kind, name);
      }
      Dispatch(self, snapshot);
    }
    return watch_id;
  }

  void Unwatch(int id) override {
    std::lock_guard<std::mutex> dispatch(dispatch_mutex_);
    std::lock_guard<std::mutex> sub(sub_mutex_);
    watches_.erase(std::remove_if(watches_.begin(), watches_.end(),
                                  [id](const WatchEntry& w) { return w.id == id; }),
                   watches_.end());
  }

  void Clear() override {
    std::lock_guard<std::mutex> dispatch(dispatch_mutex_);
    {
      std::lock_guard<std::mutex> data(data_mutex_);
      records_.clear();
      by_key_.clear();
    }
    {
      std::lock_guard<std::mutex> sub(sub_mutex_);
      watches_.clear();
    }
    // 计数随实例生命周期：清空记录时一并归零。
    registered_.store(0, std::memory_order_relaxed);
    unregistered_.store(0, std::memory_order_relaxed);
    query_ok_.store(0, std::memory_order_relaxed);
    query_failed_.store(0, std::memory_order_relaxed);
    watch_dispatched_.store(0, std::memory_order_relaxed);
  }

  RegistryStats Stats() override {
    RegistryStats stats;
    stats.registered = registered_.load(std::memory_order_relaxed);
    stats.unregistered = unregistered_.load(std::memory_order_relaxed);
    stats.query_ok = query_ok_.load(std::memory_order_relaxed);
    stats.query_failed = query_failed_.load(std::memory_order_relaxed);
    stats.watch_dispatched = watch_dispatched_.load(std::memory_order_relaxed);
    {
      std::lock_guard<std::mutex> data(data_mutex_);
      stats.records = static_cast<std::uint64_t>(records_.size());
    }
    return stats;
  }

 private:
  std::vector<EndpointRecord> SnapshotLocked(RegistryKind kind,
                                             const std::string& name) const {
    std::vector<EndpointRecord> out;
    auto it = by_key_.find(Key(kind, name));
    if (it == by_key_.end()) return out;
    for (EndpointRecordId id : it->second) {
      auto rec = records_.find(id);
      if (rec != records_.end()) out.push_back(rec->second);
    }
    return out;
  }

  std::vector<WatchEntry> WatchersLocked(RegistryKind kind,
                                         const std::string& name) const {
    std::vector<WatchEntry> out;
    for (const auto& w : watches_) {
      if (w.kind == kind && w.name == name && w.cb) out.push_back(w);
    }
    return out;
  }

  // 逐订阅者计算视图：不同 backend 的 watcher 只看到各自后端的记录。
  void Dispatch(const std::vector<WatchEntry>& watchers,
                const std::vector<EndpointRecord>& snapshot) {
    for (const auto& w : watchers) {
      if (!w.cb) continue;
      try {
        w.cb(ViewFor(snapshot, w.backend));
        watch_dispatched_.fetch_add(1, std::memory_order_relaxed);
      } catch (...) {
        FY_ERROR("memory registry: watch callback threw");
      }
    }
  }

  // 锁序恒为 dispatch_mutex_ -> data_mutex_/sub_mutex_；回调在 dispatch 锁内派发。
  std::mutex dispatch_mutex_;
  std::mutex data_mutex_;
  std::mutex sub_mutex_;
  std::map<EndpointRecordId, EndpointRecord> records_;
  std::map<std::string, std::set<EndpointRecordId>> by_key_;
  std::vector<WatchEntry> watches_;
  EndpointRecordId next_id_ = 1;
  int next_watch_id_ = 1;

  // 诊断计数（见 core/registry.h 的 RegistryStats）；内存后端没有远端交互，
  // reconcile_* 与 elections/replayed 恒为 0。
  std::atomic<std::uint64_t> registered_{0};
  std::atomic<std::uint64_t> unregistered_{0};
  std::atomic<std::uint64_t> query_ok_{0};
  std::atomic<std::uint64_t> query_failed_{0};
  std::atomic<std::uint64_t> watch_dispatched_{0};
};

}  // namespace

std::shared_ptr<IRegistry> MakeMemoryRegistry() {
  return std::make_shared<MemoryRegistry>();
}

}  // namespace detail
}  // namespace firefly
