// Firefly 下游消费方最小程序（第一批 1.4 门禁）。
// 只使用公共头：验证安装/集成后的头、库、链接依赖与 C++17 要求。
#if defined(_MSVC_LANG)
static_assert(_MSVC_LANG >= 201703L,
              "Firefly target interface must propagate C++17");
#else
static_assert(__cplusplus >= 201703L,
              "Firefly target interface must propagate C++17");
#endif

#include <cstdio>

#include "firefly/firefly.h"

int main() {
  if (!firefly::Init("firefly_downstream")) {
    std::fprintf(stderr, "downstream: Init failed\n");
    return 1;
  }
  auto node = firefly::CreateNode("downstream_node");
  if (!node) {
    std::fprintf(stderr, "downstream: CreateNode failed\n");
    return 2;
  }
  if (!firefly::OK()) {
    std::fprintf(stderr, "downstream: runtime not OK\n");
    return 3;
  }
  node.value.reset();
  firefly::Clear();
  std::printf("firefly_downstream OK\n");
  return 0;
}
