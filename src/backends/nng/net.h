#ifndef FIREFLY_DETAIL_NET_H_
#define FIREFLY_DETAIL_NET_H_

#include <cstdint>
#include <string>

#include <nng/nng.h>
#include <nng/protocol/pubsub0/pub.h>
#include <nng/protocol/pubsub0/sub.h>
#include <nng/protocol/reqrep0/rep.h>
#include <nng/protocol/reqrep0/req.h>

namespace firefly {
namespace detail {
namespace net_detail {

inline void SetBindError(std::string* error, const char* step, int code,
                         const std::string& extra = std::string()) {
  if (error == nullptr) return;
  *error = std::string(step) + " failed: " + nng_strerror(code) + " (" +
           std::to_string(code) + ")";
  if (!extra.empty()) *error += "; " + extra;
}

// 从监听器回读的 URL 里取出端口。允许尾部 '/'（部分传输会带上目录分隔符），
// IPv6 字面量（[...]:port）也能按最后一个 ':' 切开。端口必须是 1..65535。
inline bool ParseListenerPort(const std::string& url, int* port) {
  static const std::string kPrefix = "tcp://";
  if (url.compare(0, kPrefix.size(), kPrefix) != 0) return false;
  std::string trimmed = url;
  while (!trimmed.empty() && trimmed.back() == '/') trimmed.pop_back();
  const auto colon = trimmed.rfind(':');
  if (colon == std::string::npos || colon + 1 >= trimmed.size()) return false;
  int value = 0;
  for (std::size_t i = colon + 1; i < trimmed.size(); ++i) {
    const char c = trimmed[i];
    if (c < '0' || c > '9') return false;
    value = value * 10 + (c - '0');
    if (value > 65535) return false;
  }
  if (value <= 0) return false;
  *port = value;
  return true;
}

}  // namespace net_detail

// 绑定 tcp://127.0.0.1:0，由操作系统分配端口，再从监听器回读实际端口。
// 成功后 *lp 持有监听器、*out_url 为规范的 tcp://127.0.0.1:PORT 串（沿用既有
// 发布/查询/拨号格式）；失败时关闭已打开的监听器，把具体 NNG 错误写入
// *error（可为空）并返回 false，避免调用方只拿到一个无原因的失败。
inline bool BindTcpLoopbackPort(nng_socket sock, nng_listener* lp,
                                std::string* out_url, std::string* error) {
  if (lp == nullptr || out_url == nullptr) {
    if (error != nullptr) *error = "null listener or url output";
    return false;
  }
  nng_listener listener = NNG_LISTENER_INITIALIZER;
  int r = nng_listen(sock, "tcp://127.0.0.1:0", &listener, 0);
  if (r != 0) {
    net_detail::SetBindError(error, "nng_listen(tcp://127.0.0.1:0)", r);
    return false;
  }

  char* bound = nullptr;
  r = nng_listener_getopt_string(listener, NNG_OPT_URL, &bound);
  if (r != 0) {
    nng_listener_close(listener);
    net_detail::SetBindError(error, "nng_listener_getopt_string(NNG_OPT_URL)",
                             r);
    return false;
  }
  const std::string raw = (bound != nullptr) ? bound : "";
  if (bound != nullptr) nng_strfree(bound);

  int port = 0;
  if (!net_detail::ParseListenerPort(raw, &port)) {
    // 回读串无法给出可用端口时不能把 0 端口或未解析串发布出去：
    // 先关闭监听器释放端口，再把回读结果作为定位线索交给创建路径。
    nng_listener_close(listener);
    if (error != nullptr) {
      *error = "listener url not parseable: \"" + raw + "\"";
    }
    return false;
  }

  *lp = listener;
  *out_url = "tcp://127.0.0.1:" + std::to_string(port);
  return true;
}

// 从注册中心查询的字符串地址构建 tcp URL（保证 tcp:// 前缀）
inline std::string ToTcpUrl(const std::string& host_port) {
  if (host_port.rfind("tcp://", 0) == 0) {
    return host_port;
  }
  return "tcp://" + host_port;
}

}  // namespace detail
}  // namespace firefly

#endif  // FIREFLY_DETAIL_NET_H_
