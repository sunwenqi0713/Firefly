#include "core/interfaces.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>

#include <nng/nng.h>
#include <nng/protocol/pubsub0/pub.h>
#include <nng/protocol/pubsub0/sub.h>
#include <nng/protocol/reqrep0/rep.h>
#include <nng/protocol/reqrep0/req.h>

#include "firefly/common/log.h"
#include "firefly/common/types.h"
#include "core/backend_access.h"
#include "backends/nng/net.h"

namespace firefly {
namespace detail {
namespace {

// NNG socket 的 RAII 句柄：只由四个角色适配器在内部使用，不再是通用 ISocket。
class NngSocket final {
 public:
  ~NngSocket() { Close(); }

  nng_socket& Socket() noexcept { return sock_; }

  void Close() {
    if (sock_.id != 0) {
      nng_close(sock_);
      sock_.id = 0;
    }
  }

 private:
  nng_socket sock_{0};
};

// 绝对截止时间 → 正整数毫秒；每个阻塞点之前都重新计算，绝不复用旧预算。
int RemainingMs(Deadline deadline) noexcept {
  const auto now = std::chrono::steady_clock::now();
  if (now >= deadline) return 0;
  const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                      deadline - now)
                      .count();
  const auto ms = (us + 999) / 1000;
  if (ms > std::numeric_limits<int>::max()) return std::numeric_limits<int>::max();
  return static_cast<int>(ms);
}

TransferStatus MapNngStatus(int r) noexcept {
  if (r == 0) return TransferStatus::kOk;
  if (r == NNG_EAGAIN) return TransferStatus::kWouldBlock;
  if (r == NNG_ETIMEDOUT) return TransferStatus::kTimeout;
  if (r == NNG_ECLOSED || r == NNG_ECANCELED) return TransferStatus::kClosed;
  if (r == NNG_EINVAL) return TransferStatus::kInvalidArgument;
  return TransferStatus::kIoError;
}

// 传输层接收硬上限：在**分配之前**挡掉超额帧。NNG 的语义是「对端发来的消息
// 超过该值时整条丢弃，0 表示不限」，因此它挡住的正是"对端声称要发一个巨大
// 消息"这类分配型攻击；被丢掉的帧不会到达本进程，也就无法计入统计。
//
// 该选项必须在任何 listener/dialer 建立之前设置，所以只在 socket 刚打开时调用。
// 设置后立刻回读：所支持版本（1.11）对 sub0/rep0/req0 的 socket 级设置可读，
// 回读不一致说明语义与预期不符，宁可让建端失败，也不要在"以为有上限"的状态下
// 运行。失败路径由调用方转成创建失败（kTransport），不静默降级。
TransferStatus ApplyRecvMaxSize(nng_socket sock, std::size_t limit,
                                const char* role) {
  int r = nng_socket_set_size(sock, NNG_OPT_RECVMAXSZ, limit);
  if (r != 0) {
    FY_WARN("%s: set recv-size-max=%zu: %s", role, limit, nng_strerror(r));
    return MapNngStatus(r);
  }
  std::size_t actual = 0;
  r = nng_socket_get_size(sock, NNG_OPT_RECVMAXSZ, &actual);
  if (r != 0) {
    FY_WARN("%s: get recv-size-max: %s", role, nng_strerror(r));
    return MapNngStatus(r);
  }
  if (actual != limit) {
    FY_WARN("%s: recv-size-max readback %zu != %zu", role, actual, limit);
    return TransferStatus::kIoError;
  }
  return TransferStatus::kOk;
}

// ---------------- Publisher / Subscriber（T1） ----------------

class NngPublisher final : public Publisher {
 public:
  explicit NngPublisher(std::unique_ptr<NngSocket> sock) : sock_(std::move(sock)) {}

  TransferStatus Bind(std::string* endpoint, std::string* error) override {
    if (endpoint == nullptr) return TransferStatus::kInvalidArgument;
    if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
    nng_listener listener = NNG_LISTENER_INITIALIZER;
    if (!BindTcpLoopbackPort(sock_->Socket(), &listener, endpoint, error)) {
      return TransferStatus::kIoError;
    }
    return TransferStatus::kOk;
  }

  TransferStatus Send(const std::string& bytes) override {
    if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
    int r = nng_send(sock_->Socket(), const_cast<char*>(bytes.data()),
                     bytes.size(), NNG_FLAG_NONBLOCK);
    return MapNngStatus(r);
  }

  void Close() override {
    if (closed_.exchange(true, std::memory_order_acq_rel)) return;
    std::lock_guard<std::mutex> lock(io_mutex_);
    sock_->Close();
  }

 private:
  std::unique_ptr<NngSocket> sock_;
  std::mutex io_mutex_;
  std::atomic<bool> closed_{false};
};

class NngSubscriber final : public Subscriber {
 public:
  explicit NngSubscriber(std::unique_ptr<NngSocket> sock) : sock_(std::move(sock)) {}

  TransferStatus UpdatePublishers(
      const std::vector<std::string>& endpoints) override {
    if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
    std::vector<std::string> desired;
    for (const auto& endpoint : endpoints) {
      if (!endpoint.empty()) desired.push_back(endpoint);
    }
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
    for (auto it = dialers_.begin(); it != dialers_.end();) {
      if (std::find(desired.begin(), desired.end(), it->first) ==
          desired.end()) {
        nng_dialer_close(it->second);
        it = dialers_.erase(it);
      } else {
        ++it;
      }
    }
    for (const auto& endpoint : desired) {
      if (dialers_.count(endpoint) != 0) continue;
      nng_dialer dialer = NNG_DIALER_INITIALIZER;
      int r = nng_dial(sock_->Socket(), endpoint.c_str(), &dialer, 0);
      if (r != 0) return MapNngStatus(r);
      dialers_[endpoint] = dialer;
    }
    return TransferStatus::kOk;
  }

  TransferStatus Receive(std::string* bytes, Deadline deadline) override {
    if (bytes == nullptr) return TransferStatus::kInvalidArgument;
    for (;;) {
      if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
      const int left = RemainingMs(deadline);
      if (left <= 0) return TransferStatus::kTimeout;
      void* data = nullptr;
      size_t size = 0;
      int r = 0;
      {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
        r = nng_recv(sock_->Socket(), &data, &size,
                     NNG_FLAG_ALLOC | NNG_FLAG_NONBLOCK);
      }
      if (r == 0) {
        bytes->assign(static_cast<char*>(data), size);
        nng_free(data, size);
        return TransferStatus::kOk;
      }
      TransferStatus status = MapNngStatus(r);
      if (status == TransferStatus::kWouldBlock) {
        // 非阻塞轮询 + 条件变量等待：Close() 可立刻唤醒，且不需要 sleep 固定时长。
        std::unique_lock<std::mutex> wait_lock(wait_mutex_);
        cv_.wait_for(wait_lock,
                     std::chrono::milliseconds(std::min(left, 20)),
                     [this] { return closed_.load(std::memory_order_acquire); });
        continue;
      }
      return status;
    }
  }

  void Close() override {
    if (closed_.exchange(true, std::memory_order_acq_rel)) return;
    {
      std::lock_guard<std::mutex> lock(io_mutex_);
      for (auto& kv : dialers_) nng_dialer_close(kv.second);
      dialers_.clear();
      sock_->Close();
    }
    cv_.notify_all();
  }

 private:
  std::unique_ptr<NngSocket> sock_;
  std::mutex io_mutex_;
  std::map<std::string, nng_dialer> dialers_;  // 受 io_mutex_ 保护
  std::mutex wait_mutex_;
  std::condition_variable cv_;
  std::atomic<bool> closed_{false};
};

// ---------------- RpcRequester / RpcResponder（T3） ----------------

// 适配器私有的不透明 token：Core 只能看到 ReplyToken 的虚析构接口。
class NngReplyToken final : public ReplyToken {
 public:
  NngReplyToken(const void* owner, std::uint64_t sequence)
      : owner_(owner), sequence_(sequence) {}
  const void* Owner() const noexcept { return owner_; }
  std::uint64_t Sequence() const noexcept { return sequence_; }

 private:
  const void* owner_;
  std::uint64_t sequence_;
};

// 轮询切片：NNG 没有可用的完成通知，所有"等到某个时刻"都用它把等待切成
// 短段，段间检查 closed。对端因此最多需要一个切片才能取走一帧——应答端关停
// 时给最后一帧的刷出窗口以它为单位（见 NngResponder::FlushRecentReply）。
constexpr int kPollSliceMs = 20;

void WaitSlice(std::condition_variable& cv, std::unique_lock<std::mutex>& lock,
               Deadline deadline, const std::atomic<bool>& closed) {
  const int left = RemainingMs(deadline);
  if (left <= 0) return;
  cv.wait_for(lock, std::chrono::milliseconds(std::min(left, kPollSliceMs)),
              [&closed] { return closed.load(std::memory_order_acquire); });
}

class NngRequester final : public RpcRequester {
 public:
  ~NngRequester() override { Close(); }

  TransferStatus Exchange(const std::string& endpoint, const std::string& request,
                          Deadline deadline, std::string* response) override {
    if (response == nullptr) return TransferStatus::kInvalidArgument;
    if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;

    // 发送阶段：EAGAIN 表示本次 send 未发生，可安全重试同一请求。
    for (;;) {
      if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
      if (RemainingMs(deadline) <= 0) {
        MarkBroken();
        return TransferStatus::kTimeout;
      }
      int r = 0;
      {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
        TransferStatus ready = EnsureSocketLocked(endpoint);
        if (ready != TransferStatus::kOk) return ready;
        r = nng_send(sock_->Socket(), const_cast<char*>(request.data()),
                     request.size(), NNG_FLAG_NONBLOCK);
      }
      TransferStatus status = MapNngStatus(r);
      if (status == TransferStatus::kOk) break;
      if (status != TransferStatus::kWouldBlock) {
        MarkBroken();
        return status;
      }
      std::unique_lock<std::mutex> wait_lock(wait_mutex_);
      WaitSlice(cv_, wait_lock, deadline, closed_);
    }

    // 接收阶段：REQ 单在途由 Core 的单执行者保证；超时后标记连接失配，
    // 下次 Exchange 重建 socket，避免把迟到的响应配给后续请求。
    for (;;) {
      if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
      if (RemainingMs(deadline) <= 0) {
        MarkBroken();
        return TransferStatus::kTimeout;
      }
      void* data = nullptr;
      size_t size = 0;
      int r = 0;
      {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
        r = nng_recv(sock_->Socket(), &data, &size,
                     NNG_FLAG_ALLOC | NNG_FLAG_NONBLOCK);
      }
      if (r == 0) {
        response->assign(static_cast<char*>(data), size);
        nng_free(data, size);
        return TransferStatus::kOk;
      }
      TransferStatus status = MapNngStatus(r);
      if (status == TransferStatus::kWouldBlock) {
        std::unique_lock<std::mutex> wait_lock(wait_mutex_);
        WaitSlice(cv_, wait_lock, deadline, closed_);
        continue;
      }
      MarkBroken();
      return status;
    }
  }

  void Close() override {
    if (closed_.exchange(true, std::memory_order_acq_rel)) return;
    {
      std::lock_guard<std::mutex> lock(io_mutex_);
      if (sock_) sock_->Close();
    }
    cv_.notify_all();
  }

 private:
  // 调用前必须持有 io_mutex_。
  TransferStatus EnsureSocketLocked(const std::string& endpoint) {
    if (sock_ && !broken_ && endpoint_ == endpoint) return TransferStatus::kOk;
    if (sock_) sock_->Close();
    sock_.reset();
    auto fresh = std::make_unique<NngSocket>();
    int r = nng_req0_open(&fresh->Socket());
    if (r != 0) return MapNngStatus(r);
    // 响应帧比负载多 8 字节 FFRP 帧头，接收硬上限按帧长设置。
    TransferStatus limited =
        ApplyRecvMaxSize(fresh->Socket(), kMaxRpcFrameBytes, "requester");
    if (limited != TransferStatus::kOk) return limited;
    // 一次 Exchange 只允许一次投递尝试。req0 默认会在 REQ_RESENDTIME 到期
    // 或**对端断连**时自动重发同一个请求，那会让同一次调用再次进入服务端
    // handler；Firefly 不要求业务幂等，因此关掉重发（0 = 不设重发计时器），
    // 是否重试由调用方按业务语义决定。设置失败就放弃本次建连，避免在不知情
    // 的情况下退回"可能重复执行"的行为。
    r = nng_socket_set_ms(fresh->Socket(), NNG_OPT_REQ_RESENDTIME, 0);
    if (r != 0) {
      FY_WARN("nng req0 resend-off: %s", nng_strerror(r));
      return MapNngStatus(r);
    }
    r = nng_dial(fresh->Socket(), endpoint.c_str(), nullptr, 0);
    if (r != 0) return MapNngStatus(r);
    sock_ = std::move(fresh);
    endpoint_ = endpoint;
    broken_ = false;
    return TransferStatus::kOk;
  }

  void MarkBroken() {
    std::lock_guard<std::mutex> lock(io_mutex_);
    broken_ = true;
    if (sock_) sock_->Close();  // REQ 状态机失配，下次重建
  }

  std::unique_ptr<NngSocket> sock_;
  std::string endpoint_;
  bool broken_ = false;  // 受 io_mutex_ 保护
  std::mutex io_mutex_;
  std::mutex wait_mutex_;
  std::condition_variable cv_;
  std::atomic<bool> closed_{false};
};

class NngResponder final : public RpcResponder {
 public:
  explicit NngResponder(std::unique_ptr<NngSocket> sock) : sock_(std::move(sock)) {}
  ~NngResponder() override { Close(); }

  TransferStatus Bind(std::string* endpoint, std::string* error) override {
    if (endpoint == nullptr) return TransferStatus::kInvalidArgument;
    if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
    std::lock_guard<std::mutex> lock(io_mutex_);
    if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
    nng_listener listener = NNG_LISTENER_INITIALIZER;
    if (!BindTcpLoopbackPort(sock_->Socket(), &listener, endpoint, error)) {
      return TransferStatus::kIoError;
    }
    return TransferStatus::kOk;
  }

  TransferStatus Receive(std::string* request, std::unique_ptr<ReplyToken>* token,
                         Deadline deadline) override {
    if (request == nullptr || token == nullptr) {
      return TransferStatus::kInvalidArgument;
    }
    for (;;) {
      if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
      if (RemainingMs(deadline) <= 0) return TransferStatus::kTimeout;
      void* data = nullptr;
      size_t size = 0;
      int r = 0;
      {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
        r = nng_recv(sock_->Socket(), &data, &size,
                     NNG_FLAG_ALLOC | NNG_FLAG_NONBLOCK);
      }
      if (r == 0) {
        request->assign(static_cast<char*>(data), size);
        nng_free(data, size);
        *token = std::make_unique<NngReplyToken>(this, next_token_++);
        return TransferStatus::kOk;
      }
      TransferStatus status = MapNngStatus(r);
      if (status == TransferStatus::kWouldBlock) {
        std::unique_lock<std::mutex> wait_lock(wait_mutex_);
        WaitSlice(cv_, wait_lock, deadline, closed_);
        continue;
      }
      return status;
    }
  }

  TransferStatus Reply(std::unique_ptr<ReplyToken> token,
                       const std::string& frame, Deadline deadline) override {
    auto* nng_token = dynamic_cast<NngReplyToken*>(token.get());
    if (nng_token == nullptr || nng_token->Owner() != this) {
      return TransferStatus::kInvalidArgument;
    }
    for (;;) {
      if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
      if (RemainingMs(deadline) <= 0) return TransferStatus::kTimeout;
      int r = 0;
      {
        std::lock_guard<std::mutex> lock(io_mutex_);
        if (closed_.load(std::memory_order_acquire)) return TransferStatus::kClosed;
        r = nng_send(sock_->Socket(), const_cast<char*>(frame.data()),
                     frame.size(), NNG_FLAG_NONBLOCK);
      }
      TransferStatus status = MapNngStatus(r);
      if (status == TransferStatus::kOk) {
        // 记下最后一帧的发出时刻：Close() 据此决定是否留刷出窗口。
        last_reply_ticks_.store(
            std::chrono::steady_clock::now().time_since_epoch().count(),
            std::memory_order_release);
        return status;
      }
      if (status != TransferStatus::kWouldBlock) return status;
      std::unique_lock<std::mutex> wait_lock(wait_mutex_);
      WaitSlice(cv_, wait_lock, deadline, closed_);
    }
  }

  void Close() override {
    FlushRecentReply();
    if (closed_.exchange(true, std::memory_order_acq_rel)) return;
    {
      std::lock_guard<std::mutex> lock(io_mutex_);
      if (sock_) sock_->Close();
    }
    cv_.notify_all();
  }

 private:
  // 应答帧写出后立刻 nng_close：NNG 关闭 socket 会取消该 pipe 上挂起的读，
  // 内核于是以 RST 而非 FIN 中止连接，**对端尚未取走的已收数据被一并丢弃**，
  // 调用方拿到的是 kTransport 而不是业务结果。实测（tests/runtime_shutdown_test.cpp
  // 的排空用例）关停紧跟最后一次应答时必定命中。
  //
  // 因此关停前给最后一帧留一个有限的刷出窗口：对端在自己的轮询切片内就会把
  // 帧取进用户态，取走之后再收到 RST 也无损。窗口按「最近一次应答的时刻」算，
  // 空闲已久的关停不付这份代价——服务常态关停通常是秒级空闲后发生。
  //
  // 4 个切片：一个切片是轮询粒度（Windows 上 wait_for 受计时器精度影响实际可达
  // 2 倍），再留一倍给线程调度。
  static constexpr auto kReplyFlushWindow =
      std::chrono::milliseconds(4 * kPollSliceMs);

  void FlushRecentReply() {
    const std::int64_t ticks = last_reply_ticks_.load(std::memory_order_acquire);
    if (ticks == 0) return;
    const auto sent_at = std::chrono::steady_clock::time_point(
        std::chrono::steady_clock::duration(ticks));
    const auto flush_until = sent_at + kReplyFlushWindow;
    const auto now = std::chrono::steady_clock::now();
    if (now < flush_until) std::this_thread::sleep_for(flush_until - now);
  }

  std::unique_ptr<NngSocket> sock_;
  std::mutex io_mutex_;
  std::mutex wait_mutex_;
  std::condition_variable cv_;
  std::atomic<bool> closed_{false};
  // 最后一次成功应答的 steady_clock 刻度；0 表示从未应答。
  std::atomic<std::int64_t> last_reply_ticks_{0};
  std::uint64_t next_token_ = 1;  // 只由 Receive 所在 worker 访问
};

}  // namespace

class NngTransportFactory final : public IEndpointFactory {
 public:
  // 与发现层 kDefaultBackend 同名：注册记录缺 backend 时由 Registry 填 "nng"，
  // Core 侧过滤才能与旧版记录对上。
  const char* BackendName() const override { return "nng"; }
  std::unique_ptr<Publisher> CreatePublisher() override {
    auto sock = std::make_unique<NngSocket>();
    if (nng_pub0_open(&sock->Socket()) != 0) return nullptr;
    return std::make_unique<NngPublisher>(std::move(sock));
  }
  std::unique_ptr<Subscriber> CreateSubscriber() override {
    auto sock = std::make_unique<NngSocket>();
    if (nng_sub0_open(&sock->Socket()) != 0) return nullptr;
    if (nng_setopt(sock->Socket(), NNG_OPT_SUB_SUBSCRIBE, "", size_t(0)) != 0) {
      return nullptr;
    }
    // Pub/Sub 载荷无协议头，接收上限就是负载上限。
    if (ApplyRecvMaxSize(sock->Socket(), kMaxPayloadBytes, "subscriber") !=
        TransferStatus::kOk) {
      return nullptr;
    }
    return std::make_unique<NngSubscriber>(std::move(sock));
  }
  std::unique_ptr<RpcRequester> CreateRequester() override {
    return std::make_unique<NngRequester>();
  }
  std::unique_ptr<RpcResponder> CreateResponder() override {
    auto sock = std::make_unique<NngSocket>();
    if (nng_rep0_open(&sock->Socket()) != 0) return nullptr;
    // 请求方向是裸负载、响应方向带 FFRP 帧头，接收上限按较长的帧设置。
    if (ApplyRecvMaxSize(sock->Socket(), kMaxRpcFrameBytes, "responder") !=
        TransferStatus::kOk) {
      return nullptr;
    }
    return std::make_unique<NngResponder>(std::move(sock));
  }
};

std::shared_ptr<IEndpointFactory> MakeNngEndpointFactory() {
  static auto factory = std::make_shared<NngTransportFactory>();
  return factory;
}

}  // namespace detail
}  // namespace firefly
