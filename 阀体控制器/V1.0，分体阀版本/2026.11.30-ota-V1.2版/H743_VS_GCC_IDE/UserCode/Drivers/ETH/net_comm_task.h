#ifndef __NET_COMM_TASK_H
#define __NET_COMM_TASK_H

#ifdef __cplusplus
extern "C" {
#endif
#include "project_config.h"
#include "FreeRTOS.h"
#include "queue.h"
#include "lwip.h"
#include "lwip/udp.h"
#include "lwip/tcp.h"
#include "lwip/netif.h"
#include "lwip/ip_addr.h"
#include "lwip/pbuf.h"
#include "lwip/igmp.h"// 加入IGMP头文件以支持组播
#include "lwip/netif.h"
#include "cmsis_os.h"
#include "cJSON.h"
#include "string.h"
#include "stdio.h"
#include <stdint.h>
#include "rtc_clock.h"  // 引入RTC相关函数声明
#include "HMAC-SHA256.h"
#include "flashdb.h"// FlashDB 头文件
#include "ethernetif.h"   // 包含LAN8742驱动的头文件
#include "LAN8742.h"      // 如果工程里有单独的PHY驱动头文件，也加上
#include "lwip/autoip.h" //启用 169.254.x.x 本地链路 IP 功能
#include "timers.h"// FreeRTOS定时器头文件
#include "running_logic.h"
#include "lwip/apps/sntp.h"// SNTP客户端头文件
#include "lwip/dns.h"// DNS解析头文件
#include <inttypes.h>// PRIx64等格式化宏定义
#include "usart.h"
#include "lwip/memp.h"
//#include "syncif.h"

//======================== 以太网 ================================
#define UDP_LISTEN_PORT     50000
#define TCP_SERVER_PORT     50010

#define BROADCAST_ADDR      "255.255.255.255"
#define MULTICAST_ADDR      "239.255.100.100"

//======================== 安全参数 =============================
#define TIME_VALID_SEC      60  // 时间戳 ±60s
#define REQ_TIMEOUT_MS      2000U   // 单次请求超时 2s
#define HEARTBEAT_PERIOD_MS 20000U  // 设备心跳 20s
#define HB_LOST_MAX         2    //连续2次无回复则重连

//======================== 缓存大小 =============================
#define RX_BUF_SIZE         2048
#define UDP_MSG_QUEUE_LEN   8
#define TASK_DATA_MAX       8
#define TCP_TASK_QUEUE_LEN  16
#define TASK_ID_LEN         48  // 根据实际任务ID长度定义，按需调整

//======================== 错误码 ===============================
// err_code 12：分次批次丢弃上报。入表时 exec_at==0 的立即任务会被赋为当前 Unix 秒作基准，
//              与定时批次统一走"到点执行 + 超 SPLIT_EXEC_TIMEOUT_SEC(10s) 丢弃"，超时即报此码
//              （不按当下状态细分；运行模式由 error_msg 的 running_mode 带出，忙闲状态不上报）。均回填 sub 索引。
#define SPLIT_EXEC_TIMEOUT_SEC  10U     // 批次触发超时窗口（秒）：exec_at 到点后超过此值未下发则丢弃该批


//========================重启掉电存储参数 ===============================
#define REBOOT_MAGIC_NUM    0x52454254  // ASCII: "REBT"，固定校验标记
#define KV_KEY_REBOOT_INFO  "reboot_info" // KV节点名

//======================== 结构体定义 =============================
typedef struct {
    uint8_t  ip[4];         //IP地址
    uint8_t  netmask[4];    //子网掩码
    uint8_t  gateway[4];    //网关
    uint8_t  server_ip[4];  //服务器IP
    uint8_t  configured;
} NetConfig_t;

typedef struct
{
    char data[1500];
    uint16_t len;
    ip4_addr_t src_ip;
    uint16_t src_port;
}UdpMsgTypeDef;

//设备子状态结构体
typedef struct
{
    uint8_t is_oiling;          //整机是否正在注油，0 false 1 true
    uint16_t current_inj_id;    //当前正在注油的注油器ID，0表示无
    char current_task_id[48];   //当前正在执行的任务ID，空字符串表示无
    uint32_t current_task_start;//当前任务开始时间，单位ms，Unix时间戳
    uint32_t estimated_complete;//预计完成时间，单位ms，Unix时间戳
}DevStatus_t;

// heartbeat心跳整体入参
typedef struct
{
    uint8_t run_status;         // 运行状态：0=停止，1=运行
    DevStatus_t dev_status;
    uint32_t uptime_sec;        // 设备运行时间(秒)：HAL_GetTick()/1000，开机计时，约49.7天回绕
} HeartBeatParam_t;

// 状态应答 state_response->injectors数组单项
typedef struct
{
    uint32_t inj_acvs;          //实际注油量
    uint16_t inj_id;            //当前注油器ID，1-8
    // uint32_t inj_jr;         //今日注油次数
    uint8_t  status;            //0=正常,1=禁用,2=故障
    uint32_t inj_ts;            //注油间隔
    uint32_t inj_vs;            //单次注油量
    uint32_t progress_ts;       //距离下次注油剩余倒计时秒数
    uint16_t last_error_code;   //最后错误代码，0表示无错误
    char last_error_msg[48];    //最后错误信息
}InjectorItem_t;

//状态应答 state_response
typedef struct
{
    uint8_t run_status;                 // 运行状态：0=停止，1=运行
    uint8_t running_mode;               // 运行模式：0=STARTING/1=READY/2=AUTO/3=MONITOR/4=SETTING
    DevStatus_t dev_status;
    InjectorItem_t injector;            // 仅单个端口，不再用数组（匹配协议）
} StateRespParam_t;


// 注油任务信息（本结构体不再用于上行 task_request —— 该上行报文已随协议 V2.8 于 2026-11-03 整体移除）
// 注意：本结构体现仅作【FreeRTOS 队列 xTcpTaskQueue 的传输体】，
//       只承载注油任务本体信息；分次任务字段（task_type/exec_at/sub_index/sub_total/total_x10/adj_period_sec）
//       属于【下行 task_order 解析】语义，一律放在 TaskOrderInfo_t 中，本结构体不再冗余携带。
typedef struct
{
    uint16_t inj_id;
    uint32_t inj_v;
    uint32_t inj_ts;//注油间隔（s）
    char     task_id[TASK_ID_LEN];  //任务ID
} TaskInfo_t;

// task_order 单条子任务字段，键名固定
typedef struct
{
    char task_id[48];
    uint16_t inj_id;
    uint32_t inj_ts;    // 对应报文 inj_ts
    uint32_t inj_v;
    uint8_t  task_type;       // 1=手动 2=周期 3=分次 4=伺服
    uint32_t exec_at;         // 应当执行时刻（绝对Unix秒），0=无
    uint16_t sub_index;       // 第几份（1-based），仅 task_type=3
    uint16_t sub_total;       // 总份数 K，仅 task_type=3
    uint32_t total_x10;       // 整轮总注油量（已由网关按阀体规格换算，数值亦即注油次数），仅 task_type=3
    uint32_t adj_period_sec;  // 整轮总间隔（s），仅 task_type=3
} TaskOrderInfo_t;

// execute_result 单条子任务字段，键名固定
typedef struct
{
    char task_id[48];
    uint16_t inj_id;
    // execute_result 执行状态（协议 V2.8 §3.7）：
    //   0=未开始（协议保留；本工程不上报，仅作结构体默认值）
    //   1=进行中（每完成 1 次阀体动作上报一次，actual_volume=已完成次数）
    //   2=成功  （本批/整轮最后一次动作完成，actual_volume=总次数）
    //   3=失败  （须填 error_code/error_msg，组包时才带出这两个字段）
    uint16_t execute_result;
    uint32_t actual_volume;

    uint32_t valve_act_tm;     // 阀体单次工作耗时(ms)
    uint32_t valve_total_tm;   // 阀体工作总耗时(ms)
    uint16_t valve_temp;       // 阀体温度(℃)
    uint16_t valve_hum;        // 阀体湿度(RH%)

    uint16_t error_code;
    char error_msg[96];   // 扩大以容纳带运行模式状态值的失败描述（原48字节放不下"超时描述+状态值"）
    // 新增：分次任务回报索引（契约 §3.2）
    uint16_t sub_index;        // 第几份（1-based），0=非分次
    uint16_t sub_total;        // 总份数 K，0=非分次
}ExecuteResultInfo_t;

// 全局任务绑定结构体
typedef struct
{
    char task_id[48];    // TCP下发的任务编号
    uint8_t bind_inj_id; // 该task_id绑定的注油口ID，0=无有效绑定
    // 注：原 task_type 字段已删除——上行 execute_result 不再回带该字段（协议 V2.7 该帧字段表本无此项），
    // 该字段在工程内只有赋值、没有读取消费者，属死字段。下行解析的 task_type 见 TaskOrderInfo_t.task_type。
} TaskBindInfo_t;

//======================== 阀体供油策略（分次 / 离线自主注油 / 去重） =============================
// 网关下发 inj_v / total_x10 均已按阀体规格换算为设备单位（1ml 阀体：数值即 mL，亦即注油次数）；
// 固件不再做任何量程换算，收到即用。同一轮共享同一 task_id、各批以 sub_index 区分（契约 §5.1/§6.2）。
// 离线语义（两条路径互不重叠）：
//   ① 断连前已入 g_sched_list[] 的批次 —— 无论在线离线，到点只执行【本批次 inj_v】，不做整轮集中注油；
//   ② 离线"一次性整轮注油" —— 由 g_offline_round_sched[]（按注油点分槽，每点一份）按 adj_period_sec 周期自主注 total_x10（见下方说明）。
#define SCHED_MAX           24      // 分次调度表容量：同时"挂起（未执行完）"的子任务份数上限。
                                    // 任一格执行完毕后即由调度器回收 valid=0，腾出空位供后续批次使用；
                                    // 故 24 表达的是"同时在途份数"，而非"设备一生累计份数"。
#define DEDUP_RING_MAX      48      // 去重环形缓冲容量（复合键 task_id + sub_index，纯 RAM，断线不断电）。复合键为必需：同一轮共享 task_id、各批以 sub_index 区分，单 task_id 键会误杀正常轮内第 2..K 批；另可拦下 generateTaskID 同纳秒碰撞产生的同 key 轮次（偏安全漏注）。仅真正重传（task_id 与 sub_index 均同）被拦下
#define OFFLINE_ROUND_SLOTS INJECTOR_CNT // 离线轮次计划分槽数（= 注油点数量 8），按 inj_id-1 索引；每槽一份、互不覆盖（2026-10-30）

// 分次任务调度表项（task_type=3 进入，由 task_scheduler_task 到点触发执行）
// 触发顺序：调度器每拍从所有"已到点"表项中选 exec_at 最早者触发（exec_at==0 视为立即执行、键=0 排最前；
// exec_at 相同按下标小者优先，保持稳定）。故执行顺序由 exec_at 决定，与入表顺序、槽位复用无关。
typedef struct
{
    uint8_t  valid;          // 1=表项有效（占用）；执行完毕由调度器回收置 0，腾出空位供后续批次使用
    uint8_t  done;           // 1=已触发执行（该批已下发给注油驱动）；与 valid=0 配合实现回收
    uint16_t inj_id;
    uint32_t inj_v;          // 单份注油量（mL）
    char     task_id[TASK_ID_LEN];
    uint32_t exec_at;        // 应当执行时刻（绝对 Unix 秒）；0=立即执行
    uint16_t sub_index;
    uint16_t sub_total;
} SplitTaskSched_t;

// 去重键：同一子任务（task_id + sub_index）重传时跳过，防止重复注油（契约 §4.2-6 / §6.2）
// 注意：去重键含 sub_index，否则同一轮 K 份（同 task_id 不同 sub_index，见 §5.1）会被误杀。
typedef struct
{
    char     task_id[TASK_ID_LEN];
    uint16_t sub_index;
} DedupKey_t;

// 离线轮次计划（每注油点一份）：在线收到分次批（task_type=3）时，按 inj_id-1 捕获【该注油点】的轮次配置，
// 供离线期按 adj_period_sec 周期自主一次性注整轮（契约 §6.9）。
// 2026-10-30 由单实例改为 8 槽数组：原实现只有一份全局配置，8 个注油点各自下发分次批时会因 task_id 变化
//   互相整份覆盖，最终只剩最后一个点保有离线自注油能力，其余 7 点离线期完全不注油。
// 现每点一份、互不覆盖；轮界以【本槽自己的 task_id】判定（首次见到 = 该点新一轮起点，last_fire_unix），
//   迟到的 sub_index==1 用其 exec_at 校正。故同时兼容"一个 task_id 跨多点"与"每点独立 task_id"两种下发风格。
// 职责边界：本结构【只】负责"离线状态下按时间间隔不分批次自主注油"；
// 已入 g_sched_list[] 的批次由调度器逐批正常执行（不论在线离线），两者互不重叠、不会重复注油。
typedef struct
{
    uint8_t  valid;          // 1=有有效轮次配置（在线收到过 task_type=3 批）
    uint16_t inj_id;
    uint32_t total_x10;      // 整轮总注油量（网关已换算，数值即整轮注油次数）
    uint32_t adj_period_sec; // 整轮间隔（s），驱动离线自行注油周期
    char     task_id[TASK_ID_LEN];
    uint32_t last_fire_unix; // 轮次参考时刻（绝对 Unix 秒）。
                           // 在线捕获 = 首批发 exec_at（本轮起点，用于推算下一轮何时自行注）；
                           // 离线每次周期触发后置 = now（实际触发时刻），【绝不】用 += adj_period_sec。
                           // 理由：若离线/繁忙使 now 跨过多个周期，= now 把参考拉到真实此刻、丢弃欠账
                           // （每空隙最多注 1 次，宁可少注不补）；+= period 会逐拍把漏掉的轮次连续补注
                           // （爆发超注），对油泵危险。故采用 = now（间隔只长不短、防爆发）。
} OfflineRoundSched_t;

// 槽3 当前执行份的回报上下文：解决分次多份共用全局 g_tcp_task_bind 导致的串台问题（契约 §4.1-4）
typedef struct
{
    uint8_t  valid;          // 1=有有效上下文
    char     task_id[TASK_ID_LEN];
    uint16_t inj_id;
    uint16_t sub_index;
    uint16_t sub_total;
} Slot3Ctx_t;

// 重启指令参数结构体
typedef struct {
    uint32_t delay_sec;    // 延迟重启秒数
    char reason[64];       // 重启原因
} RebootCmd_t;

// 重启持久化信息结构体，单Blob存入net_kvdb
typedef struct {
    uint32_t magic;
    char reason[64];
} RebootPersistentInfo_t;

// 发送队列消息：动态分配的字符串指针
typedef struct {
    char *data;   // 待发送的 JSON 字符串（以 '\0' 结尾）
} tcp_send_msg_t;


//======================== 参数声明 =============================
extern struct netif gnetif;     // 外部数据库句柄（系统已初始化）
extern struct fdb_kvdb net_kvdb;     // 网络独立数据库句柄
extern lan8742_Object_t LAN8742;
extern QueueHandle_t udp_msg_queue;
extern QueueHandle_t xTcpTaskQueue;
extern QueueHandle_t xRebootCmdQueue;
extern QueueHandle_t tcp_send_queue;
extern osMutexId_t uart_mutex;
extern osMutexId_t flash_kv_mutex;
extern osMutexId_t udp_pcb_mutex;
extern osMutexId_t tcp_send_mutex;
extern volatile uint8_t g_force_stop_task;//强制停止标记
extern ExecuteResultInfo_t exec_info;//任务结果上报
extern TaskBindInfo_t g_tcp_task_bind;
extern uint8_t g_current_running_inj_id;// 全局记录当前正在执行注油的出油口ID，0=无任务运行
// 阀体供油策略全局
extern SplitTaskSched_t g_sched_list[SCHED_MAX];
extern DedupKey_t g_dedup_ring[DEDUP_RING_MAX];
extern uint8_t g_dedup_wpos;
extern Slot3Ctx_t g_slot3_ctx;
extern OfflineRoundSched_t g_offline_round_sched[OFFLINE_ROUND_SLOTS];
extern uint32_t Initialization_time;//系统初始化时间，单位ms
// 温湿度全局缓存，上报统一放大10倍整型
extern uint16_t g_sht40_temp_cache;
extern uint16_t g_sht40_hum_cache;
// 外部引用系统的锁函数
extern void lock(fdb_db_t db);
extern void unlock(fdb_db_t db);
#define DEV_SN_STR_LEN  24
extern char g_device_sn[DEV_SN_STR_LEN];
extern char g_device_id[DEV_SN_STR_LEN];
extern NetConfig_t g_net_cfg;   // 网络配置（OLED 网络设置页读写，保存后重启生效）
extern volatile uint32_t g_net_cfg_ver; // 配置版本号：配网改写 g_net_cfg 时++，OLED 页据此重载
//======================== 函数声明 =============================
void GenerateDeviceSNFromUID(void);
void net_config_init(void);
void net_config_save(void);     // 将 g_net_cfg 固化到 netdb（OLED 网络设置页短按确认调用）
void udp_discover_task(void *arg);
void tcp_client_task(void *arg);
int8_t init_net_db(void);
void udp_echo_task(void *arg);
void tcp_send_execute_result(ExecuteResultInfo_t *info_arr, uint16_t arr_len);
void TCP_task_processing_task(void *argument);
void tcp_send_state_response(StateRespParam_t *p_param);
void TimeSyncTask(void *arg);
void vRebootTask(void *pvParameters);
void tcp_sender_task(void *arg);
int8_t init_reboot_db(void);
// 【通讯测试模式】模拟注油任务（线程已启用；替代 injector_task，仅以太网侧）
void test_oil_filling_task(void *arg);
void task_scheduler_task(void *argument);
#ifdef __cplusplus
}
#endif

#endif

