/* 联犀串口换网接口：USB Serial/JTAG 无回显帧驱动既有换网事务，仅正式固件编译。 */
#ifndef UR_SERIAL_PROVISION_H
#define UR_SERIAL_PROVISION_H

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/* 正常启动早期安装串口驱动并监听 begin 帧；驱动被其他使用者占用或资源不足时返回 false，
   设备其余功能不受影响。测试包的串口 REPL 已占用同一驱动，两者由构建配置互斥。 */
bool ur_serial_provision_start(void);

/* 独占换网启动：由本模块接管临时 STA 并等待 candidate 帧，成功、超时与回滚都在本模块
   受控重启；调用前必须已完成事务启动恢复，且不得同时初始化 WifiManager。 */
bool ur_serial_network_start(void);

#ifdef __cplusplus
}
#endif

#endif /* UR_SERIAL_PROVISION_H */
