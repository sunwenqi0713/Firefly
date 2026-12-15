#include "firefly/node/node.h"

#include <memory>
#include <string>
#include <utility>

#include "firefly/common/log.h"
#include "core/injection.h"
#include "core/instance_state.h"
#include "core/shutdown_manager.h"

namespace firefly {

// Node 的内部实现占位（后续阶段可承载拓扑注册等元信息）。
struct Node::Impl {};

Result<std::unique_ptr<Node>> CreateNode(const std::string& node_name,
                                         const std::string& name_space) {
  return CreateNode(node_name, name_space, nullptr);
}

Result<std::unique_ptr<Node>> CreateNode(
    const std::string& node_name, const std::string& name_space,
    const std::shared_ptr<detail::InjectionContext>& ctx) {
  using R = Result<std::unique_ptr<Node>>;
  if (detail::ValidateNodeName(node_name) != ErrorCode::kOk) {
    return R{nullptr, ErrorCode::kInvalidName,
             "CreateNode[node='" + node_name + "']: invalid node name"};
  }
  // 解析到某个实例：节点名查重与关停门控都以该实例为范围（ADR-0010 第 15 条）。
  auto injection = detail::ResolveInjection(ctx);
  if (!injection->state || !injection->state->AcceptingWork() ||
      !runtime::ShutdownManager::instance().OK()) {
    return R{nullptr, ErrorCode::kNotReady,
             "CreateNode[node='" + node_name +
                 "']: instance is stopping or the process is shutting down"};
  }
  if (!injection->state->RegisterNode(node_name)) {
    return R{nullptr, ErrorCode::kDuplicate,
             "CreateNode[node='" + node_name +
                 "']: a Node with this name already exists in this instance"};
  }
  // 保存已解析的上下文：节点属于创建它的实例，不随默认实例重建而改换装配。
  return R{std::unique_ptr<Node>(
               new Node(node_name, name_space, injection)),
           ErrorCode::kOk, ""};
}

Node::Node(const std::string& node_name, const std::string& name_space,
           const std::shared_ptr<detail::InjectionContext>& ctx)
    : node_name_(node_name),
      name_space_(name_space),
      ctx_(ctx),
      impl_(new Impl) {
  if (ctx_) state_ = ctx_->state;
  auto domain = ctx_ ? ctx_->domain : std::string();
  auto instance = ctx_ && ctx_->state ? ctx_->state->id() : std::string("i0");
  FY_INFO("node[%s] created (instance=%s%s%s)", node_name_.c_str(),
          instance.c_str(), domain.empty() ? "" : ", domain=",
          domain.c_str());
}

bool Node::Ready() const {
  // 两个条件都要：进程仍在运行（未 Init 或已 Shutdown 时一律 kNotReady，
  // 与引入实例之前一致），且本实例没有进入关停。
  if (!runtime::ShutdownManager::instance().OK()) return false;
  return !state_ || state_->AcceptingWork();
}

Node::~Node() {
  // Node 所有权契约（阶段二，选方案 b）：Node 析构只 Shutdown 由它持有的
  // readers_；Writer/Service/Client 由外部 shared_ptr 独立持有，Node 仅保存
  // weak_ptr 供查重/DeleteXxx 定位，析构时不关闭它们。DeleteXxx 是唯一的
  // 显式销毁途径。端点需在 Node 之前或之后由外部自行 Shutdown/释放。
  for (auto& kv : readers_) {
    kv.second->Shutdown();
  }
  if (state_) state_->UnregisterNode(node_name_);
  FY_INFO("node[%s] destroyed", node_name_.c_str());
}

bool Node::DeleteReader(const std::string& channel_name) {
  // 锁内标记"正在删除"，但保留 readers_ 表项：回调内并发 GetReader/Observe
  // 仍能正常拿到对象；同名 Reader 在 Shutdown 完成前一律 kDuplicate。
  std::shared_ptr<ReaderBase> victim;
  {
    std::lock_guard<std::mutex> lg(readers_mutex_);
    auto it = readers_.find(channel_name);
    if (it == readers_.end() || readers_deleting_.count(channel_name) != 0) {
      return false;  // 不存在或已在删除中
    }
    victim = it->second;
    readers_deleting_.insert(channel_name);
  }
  // 节点锁外 Shutdown：join 收线程并等待在途回调，回调可能需要 readers_mutex_。
  victim->Shutdown();
  // Shutdown 完成（线程已退出、注册已注销）后才释放名称。
  {
    std::lock_guard<std::mutex> lg(readers_mutex_);
    readers_deleting_.erase(channel_name);
    auto it = readers_.find(channel_name);
    if (it != readers_.end() && it->second == victim) readers_.erase(it);
  }
  return true;
}

void Node::Observe() {
  std::lock_guard<std::mutex> lg(readers_mutex_);
  for (auto& kv : readers_) {
    kv.second->Observe();
  }
}

void Node::ClearData() {
  std::lock_guard<std::mutex> lg(readers_mutex_);
  for (auto& kv : readers_) {
    kv.second->ClearData();
  }
}

}  // namespace firefly