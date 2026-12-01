#ifndef INC_SYNCIF_H_
#define INC_SYNCIF_H_

#include "project_config.h"
#include "msg_queue.h"
#include "FreeRTOS.h"
#include "task.h"
#include "cmsis_os.h"
#include "mbReg.h"
#include "main_logic.h"



#define APP_DB_VERSION         33

/**
 * @brief 上电强制擦除 ef_kvdb1 分区开关（一次性清理 H743 遗留数据用）
 *        0=正常（默认）；1=启动时先整区擦除 ef_kvdb1 再初始化 FlashDB。
 *        用法：置 1 编译烧录 → 上电擦除一次 → 改回 0 重新编译烧录正式版。
 *        注意：擦除会清空 sys_cfg/oled_lang 等全部 KV，设备需重新设参。
 */
#define ERASE_KV_ON_BOOT       0

#define regID_DateTime         300

// 同步任务配置
#define syncif_task_stk_size     1024*8
#define syncif_task_prio         osPriorityNormal

/**
 * 全局统一系统配置，定义在main_logic.h
 * 原main_config/injector_config全部合并至SYS_CONFIG_T sys_cfg
 */
extern __attribute__((section("._DTC_FSRAM"))) SYS_CONFIG_T sys_cfg;

/**
 * 数据同步任务句柄
 */
extern TaskHandle_t Syncif_task_handler;

/**
 * @fn void start_syncif_task(void)
 * @brief 创建并启动数据同步任务
 */
void start_syncif_task();

/**
 * @fn void Syncif_task()
 * @brief 数据同步任务主循环
 * 200ms周期：处理上位机寄存器写入 + 周期刷新Modbus输出寄存器
 */
void Syncif_task();

/**
 * @fn void sync_from_sysdb()
 * @brief FlashDB加载全局sys_cfg配置
 */
void sync_from_sysdb();

/**
 * @fn void sync_to_sysdb()
 * @brief 将当前sys_cfg写入Flash持久保存
 */
void sync_to_sysdb();

/**
 * @fn void sync_to_modbus()
 * @brief 全局状态 + sys_cfg 填充Modbus保持寄存器
 * 严格遵循油泵Modbus协议浮点×100缩放、32bit高低地址规则
 */
void sync_to_modbus();

/**
 * @fn void sync_from_modbus(_MB_REG mbMsg)
 * @brief 上位写寄存器解析、参数范围校验、故障拦截
 * 参数变更自动调用sync_to_sysdb落盘
 */
void sync_from_modbus(_MB_REG mbMsg);

/**
 * @fn void sync_injector_timers()
 * @brief 注油业务已移除，仅空声明兼容旧工程调用
 */
void sync_injector_timers();

/**
 * @fn void deinit_sysdb()
 * @brief 反初始化FlashDB数据库
 */
void deinit_sysdb();

/**
 * @fn int8_t init_sys_db()
 * @brief FlashDB初始化，加载默认键值表
 */
int8_t init_sys_db();

/**
 * @brief int8_t flashdb_format_and_reset()
 * @brief 格式化数据库，恢复出厂默认sys_cfg
 */
int8_t flashdb_format_and_reset(void);

/**
 * @brief 废弃注油配置保存接口，仅兼容编译，内部空实现
 */
void save_injector_config(void);

/**
 * @fn uint8_t sysdb_get_u8(const char *key, uint8_t def)
 * @brief 从 FlashDB 读取一个 uint8 值（以字符串存储），不存在时返回默认值
 * @note 用于 OLED 语言等独立设置，不进 sys_cfg、不占 Modbus 寄存器
 */
uint8_t sysdb_get_u8(const char *key, uint8_t def);

/**
 * @fn uint8_t sysdb_set_u8(const char *key, uint8_t val)
 * @brief 将一个 uint8 值以字符串写入 FlashDB
 * @return 1=写入成功，0=写入失败（FlashDB 返回非 FDB_NO_ERR）
 * @note 返回值供调用方判断是否落盘成功，避免界面状态与 FlashDB 不一致
 */
uint8_t sysdb_set_u8(const char *key, uint8_t val);

#endif /* INC_SYNCIF_H_ */