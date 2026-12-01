#ifndef __PROJECT_CONFIG_H
#define __PROJECT_CONFIG_H

#ifdef __cplusplus
extern "C" {
#endif

// ================================ 打印配置 ================================
// 声明，实现在 freertos.c
const char *my_basename(const char *path);

#define LOG_ENABLE              1U      // 总开关：1全部允许，0全部静默

#define LOG_NET_ENABLE          1U      // NET网络日志
#define LOG_LOGIC_ENABLE        1U      // 业务逻辑日志
#define LOG_RTS_ENABLE          1U      // FreeRTOS相关日志
#define LOG_DEBUG_ENABLE        1U      // 全量调试日志(带文件名)
#define LOG_OTA_ENABLE          1U      // OTA升级日志

/*-------------------------- NET日志 --------------------------*/
#if (LOG_ENABLE && LOG_NET_ENABLE)
//define LOG_NET(fmt, ...)          printf("[NET] " fmt "\r\n", ##__VA_ARGS__)
#define LOG_NET(fmt, ...)       printf("[NET:%d] " fmt "\r\n", __LINE__, ##__VA_ARGS__)//net_comm_task.c显示行号
#else
#define LOG_NET(fmt, ...)       ((void)0)
#endif

/*-------------------------- 业务逻辑日志 --------------------------*/
#if (LOG_ENABLE && LOG_LOGIC_ENABLE)
//#define LOG_logic(fmt, ...)       printf("[LOG] " fmt "\r\n", ##__VA_ARGS__)
#define LOG_logic(fmt, ...)     printf("[LOG:%d] " fmt "\r\n", __LINE__, ##__VA_ARGS__)//running_logic.c显示行号
#else
#define LOG_logic(fmt, ...)     ((void)0)
#endif

/*-------------------------- RTOS日志 --------------------------*/
#if (LOG_ENABLE && LOG_RTS_ENABLE)
// #define LOG_RTS(fmt, ...)       printf("[RTS] " fmt "\r\n", ##__VA_ARGS__)
#define LOG_RTS(fmt, ...)       printf("[RTS:%d] " fmt "\r\n", __LINE__, ##__VA_ARGS__)//freertos.c显示行号
#else
#define LOG_RTS(fmt, ...)       ((void)0)
#endif

/*-------------------------- OTA升级日志 --------------------------*/
#if (LOG_ENABLE && LOG_OTA_ENABLE)
#define LOG_OTA(fmt, ...)       printf("[OTA:%d] " fmt "\r\n", __LINE__, ##__VA_ARGS__)//ota.c显示行号
#else
#define LOG_OTA(fmt, ...)       ((void)0)
#endif

/*-------------------------- Debug 完整日志（文件名+行号） --------------------------*/
#if (LOG_ENABLE && LOG_DEBUG_ENABLE)
// #define LOG_Debug(fmt, ...)     printf("[%s:%d] " fmt "\r\n", __FILE__, __LINE__, ##__VA_ARGS__)
#define LOG_Debug(fmt, ...)     printf("[%s:%d] " fmt "\r\n", my_basename(__FILE__), __LINE__, ##__VA_ARGS__)//只显示文件名
#else
#define LOG_Debug(fmt, ...)     ((void)0)
#endif
//================================================================================================


// ================================ 辅助宏 ================================
// 计算数组元素个数 
#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))
//================================================================================================


// ================================ 阀门配置（两个独立开关） ================================
// VALVE_GEN : 6=6代阀，5=5代阀；只决定 Q 表 pipe 相位(var_init.c)、电机反转点(running_logic.c) 与版本号代际后缀
// VALVE_TYPE: 2=单体阀(LUB-CTRL-V2.0i)，1=分体阀(LUB-CTRL-V1.0i)；只决定型号与固件版本前缀
// 两个宏相互独立、可自由组合；升版只改 FW_VER_TAIL
#define VALVE_GEN               6
#define VALVE_TYPE              2
// 代际后缀：随 VALVE_GEN 派生，6代=6、5代=5，追加在版本号尾部
#if (VALVE_GEN == 5)
#define FW_VER_GEN              "5"
#else
#define FW_VER_GEN              "6"
#endif

// ================================ 设备配置（可修改） ================================
#define HMAC_KEY    "0123456789abcdef0123456789abcdef"
//#define DEVICE_SN               "OIL-2026-0003"
//#define DEVICE_ID               "OIL-2026-0003"
#if (VALVE_TYPE == 1)
#define DEVICE_MODEL            "LUB-CTRL-V1.0i"
#define FW_VER_PREFIX           "1"
#else
#define DEVICE_MODEL            "LUB-CTRL-V2.0i"
#define FW_VER_PREFIX           "2"
#endif
// 版本尾部单体/分体共用：升版只改这一处，单体=2.3.0i，分体=1.3.0i
// 实际版本 = 前缀 + 尾部 + 代际后缀，例如 6代单体=2.3.0i6，5代单体=2.3.0i5
#define FW_VER_TAIL             ".3.0i"
#define DEVICE_FW_VER           FW_VER_PREFIX FW_VER_TAIL FW_VER_GEN
#define DOMAIN_NAME             "FACTORY_OIL"

#define INJECTOR_CNT            8
//================================================================================================

#ifdef __cplusplus
}
#endif
#endif