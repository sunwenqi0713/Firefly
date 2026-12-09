#include "core/domain.h"

#include <cstdint>
#include <cstdlib>

namespace firefly {
namespace detail {
namespace {

std::string EnvValue(const char* name) {
  const char* value = std::getenv(name);
  return value != nullptr ? std::string(value) : std::string();
}

// FNV-1a 64 位：跨平台稳定，不依赖实现定义的 std::hash。
std::uint64_t Fnv1a64(const std::string& text) {
  std::uint64_t hash = 1469598103934665603ULL;
  for (unsigned char c : text) {
    hash ^= c;
    hash *= 1099511628211ULL;
  }
  return hash;
}

bool IsLegalDomainName(const std::string& name) {
  if (name.size() > kMaxDomainNameBytes) return false;
  for (unsigned char c : name) {
    // 域声明行走的是按行分隔的文本协议：空白、控制字符都会破坏分帧。
    if (c <= 0x20 || c >= 0x7f) return false;
  }
  return true;
}

}  // namespace

int DeriveDomainPort(const std::string& domain, bool pub) {
  const int slot = static_cast<int>(Fnv1a64(domain) % kDerivedPortSlots);
  return kDerivedPortBase + 2 * slot + (pub ? 1 : 0);
}

bool ResolveDomain(const DomainRequest& request, ResolvedDomain* out,
                   std::string* error) {
  if (out == nullptr) return false;
  const auto fail = [error](const std::string& message) {
    if (error != nullptr) *error = message;
    return false;
  };

  const std::string& name = request.domain;
  if (!name.empty() && !IsLegalDomainName(name)) {
    return fail("illegal domain name (1-" +
                std::to_string(kMaxDomainNameBytes) +
                " printable ASCII bytes, no spaces)");
  }

  out->name = name;
  const std::string& rep = request.discovery_rep_url;
  const std::string& pub = request.discovery_pub_url;

  if (name.empty()) {
    // 默认域：沿用「显式 > 环境变量 > 默认端口」的旧顺序，各项独立覆盖。
    std::string rep_url = rep.empty() ? EnvValue("FIREFLY_DISCOVERY_REP_URL") : rep;
    std::string pub_url = pub.empty() ? EnvValue("FIREFLY_DISCOVERY_PUB_URL") : pub;
    out->rep_url = rep_url.empty() ? kDefaultDiscoveryRepUrl : rep_url;
    out->pub_url = pub_url.empty() ? kDefaultDiscoveryPubUrl : pub_url;
    if (out->rep_url == out->pub_url) {
      return fail("discovery REP and PUB must not share an address");
    }
    return true;
  }

  // 命名域：要么两个地址都给，要么都不给（派生）。只给一个会让两个域共用
  // 另一半通道，是最难排查的形态，直接拒绝。
  if (rep.empty() != pub.empty()) {
    return fail("domain '" + name +
                "': discovery addresses must be given as a pair "
                "(both or neither)");
  }
  if (!rep.empty()) {
    if (rep == pub) {
      return fail("domain '" + name +
                  "': discovery REP and PUB must not share an address");
    }
    out->rep_url = rep;
    out->pub_url = pub;
    return true;
  }
  out->rep_url = "tcp://127.0.0.1:" + std::to_string(DeriveDomainPort(name, false));
  out->pub_url = "tcp://127.0.0.1:" + std::to_string(DeriveDomainPort(name, true));
  return true;
}

}  // namespace detail
}  // namespace firefly
