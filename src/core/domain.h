#ifndef FIREFLY_CORE_DOMAIN_H_
#define FIREFLY_CORE_DOMAIN_H_

// ===========================================================================
// 通信域解析（detail 层，公共头不可见）
// ===========================================================================
// 域 = 名字 + 一对冻结的发现地址。解析只做字符串运算，不碰后端，因此两个
// 后端共用同一套规则；解析结果写入 ResolvedDomain 后不再改变。
//
// 默认域（名字为空）: 显式地址 > 环境变量 > 默认端口，与引入域之前一致。
// 命名域:            显式地址（必须成对）> 名字派生；**忽略**环境变量，
//                    否则一个环境变量会把所有域指到同一端口。
// ===========================================================================

#include <string>

namespace firefly {
namespace detail {

// 默认域的发现端口。命名域的派生端口从 kDerivedPortBase 起、成对分配。
constexpr char kDefaultDiscoveryRepUrl[] = "tcp://127.0.0.1:37221";
constexpr char kDefaultDiscoveryPubUrl[] = "tcp://127.0.0.1:37222";
constexpr int kDerivedPortBase = 37600;
constexpr int kDerivedPortSlots = 400;
constexpr std::size_t kMaxDomainNameBytes = 64;

// 调用方给出的原始意图：地址留空表示「按域名解析」。
struct DomainRequest {
  std::string domain;
  std::string discovery_rep_url;
  std::string discovery_pub_url;
};

struct ResolvedDomain {
  std::string name;     // 空串 = 默认域
  std::string rep_url;  // 已补齐，可直接 bind/dial
  std::string pub_url;
};

// 解析域名与一对发现地址。失败时写 *error（可为 nullptr）并返回 false：
//   - 域名非法（非空时 1..64 字节、可打印 ASCII、不含空白或制表符）；
//   - 命名域只给了 REP/PUB 之一；
//   - 显式给出的 REP 与 PUB 相同。
bool ResolveDomain(const DomainRequest& request, ResolvedDomain* out,
                   std::string* error);

// 域名 → 派生端口（只对非空域名有意义，供测试与诊断使用）。
int DeriveDomainPort(const std::string& domain, bool pub);

}  // namespace detail
}  // namespace firefly

#endif  // FIREFLY_CORE_DOMAIN_H_
