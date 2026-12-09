#ifndef FIREFLY_INIT_H_
#define FIREFLY_INIT_H_

/// @file init.h
/// @brief 框架初始化、就绪判定与关停接口。

#include <chrono>

namespace firefly {

/**
 * @brief 初始化框架：日志、调度与关停管理。
 *
 * @param[in] binary_name 可执行文件名；当前保留但未使用，传 argv[0] 即可。
 * @return 当前实现恒返回 true，且幂等：重复调用不会再做任何组装。不要用返回值
 *         判断框架是否可用，应使用 OK()。
 * @post Init() 返回后注册中心**尚未就绪**：它为惰性启动，首次 Register、List
 *       或 Subscribe（由 CreateWriter、CreateReader、CreateService 触发）时才
 *       真正建立连接。因此 Init() 成功不代表拓扑发现可用，客户端应显式调用
 *       Client::WaitForService() 等待服务就绪。
 * @note 幂等：重复调用直接返回 true。默认域的发现地址可在首次使用前通过环境
 *       变量 FIREFLY_DISCOVERY_REP_URL、FIREFLY_DISCOVERY_PUB_URL 配置；需要
 *       独立的域、独立的发现地址或自定义关停预算时改用 firefly::Runtime
 *       （见 runtime.h）。Init() 之后再改默认域地址不会生效。
 */
bool Init(const char* binary_name);

/// @brief 框架当前是否正常运行（已 Init 且未进入关停流程）。
/// @return 正常运行为 true；未初始化或已进入关停流程为 false。
bool OK();

/// @brief 是否已进入关停流程。
/// @return 已进入关停流程为 true，否则为 false。
bool IsShutdown();

/**
 * @brief 主动触发全局关停（编程接口）。
 *
 * @post WaitForShutdown() 解除阻塞，IsShutdown() 为 true，OK() 为 false；
 *       此后所有 Create 工厂返回 kNotReady。
 * @warning 本调用只置进程标志，**不关闭任何已创建的端点**，也不停止端点线程：
 *          Writer 仍会向已绑定的端点发送，Reader 与 Service 的回调仍会继续
 *          触发，直到该端点被单独 Shutdown()、所属 Runtime 关停或析构。需要
 *          停止通信时，调用方必须自行关闭各端点或关停相应 Runtime。
 *          进程级信号（SIGINT/SIGTERM/Ctrl+C）走的是另一条路径：那是「进程要
 *          走」，会级联驱动全部实例做有界排空。详见 docs/architecture/known-gaps.md。
 * @sa firefly::Runtime::Shutdown()——实例级入口，会收敛本实例的端点。
 * @note 幂等。
 */
void Shutdown();

/// @brief 阻塞等待框架进入关停状态。
void WaitForShutdown();

/**
 * @brief 带期限等待框架进入关停状态。
 *
 * @param[in] timeout 等待上限。
 * @return 已关停返回 true；超时未关停返回 false。
 */
bool WaitForShutdownFor(std::chrono::milliseconds timeout);

/**
 * @brief 清理框架资源，允许之后重新 Init()。
 *
 * 先关停**默认域实例**：停止受理 → 在预算内排空可排空的回调（RPC handler）→
 * 注销并关闭本实例的端点 → 等待本实例全部在途回调返回；然后释放默认域租约
 * （最后一个使用者释放时发现端口随之释放），最后停止发现与信号消费。
 *
 * @post inited_ 置为 false 并触发关停；再次 Init() 会重建组装。
 * @warning 本调用只收敛默认域实例。以 firefly::Runtime 显式创建的实例互不影响，
 *          各自用自己的 Shutdown() 关停；也不受本调用触发的进程标志支配。
 * @note 端点析构时触发的迟到注销在此之后为 no-op。
 */
void Clear();

}  // namespace firefly

#endif  // FIREFLY_INIT_H_