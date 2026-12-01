#include "net_comm_task.h"
#include "syncif.h"
#include "ota.h"
#include <stdlib.h>   /* strtoul (upgrade 命令 crc 解析) */

//==== 全局静态缓冲区，替代函数内局部大数组 ====
static char sign_buf_req[512];          // 专门给 request 验签用
static char sign_buf_resp[512];         // 专门给 response 组包用
static char sign_buf_online[512];       // 专门给 online 组包用
static char sign_buf_register[512];     // 专门给 register 组包用
// static char tcp_sign_buf_1024[1024];
static char tcp_sign_buf_2048[2048];
static char tcp_rx_buf[RX_BUF_SIZE];

static struct tcp_pcb *tcp_pcb = NULL;
static struct udp_pcb *g_udp_discovery_pcb = NULL;
static uint32_t g_tcp_seq = 1;                      //tcp全局自增序列号，上电从 1 开始
static uint32_t g_udp_seq = 1;                      //udp全局自增序列号，上电从 1 开始
volatile static uint32_t g_last_cfg_seq = 0;        //上位机 -> 设备：UDP报文 seq
volatile static uint32_t g_last_cmd_seq = 0;        //上位机 -> 设备：TCP报文 seq 
volatile static uint8_t  g_network_configured = 0;  //配网成功标志：0=未配网 1=已配网
uint8_t g_is_reboot = 1;                            //设备上电状态标记：true=重启/非首次上电  false=首次上电(无历史配网)
static uint32_t reconnect_tick = 0;                 //TCP重连节流计时，避免频繁重连
static volatile uint8_t g_fast_reconnect = 0;       //配网IP变更后跳过重连节流，使用后清零
volatile static uint8_t  g_tcp_connected = 0;       //0=未真正连接 1=握手成功
// 【通讯测试模式已停用】模拟离线开关不再使用，online 判据恒按真实 g_tcp_connected
// （报文 net_test_ctrl 仍可验签通过，但不再置位该开关）
// volatile static uint8_t  g_offline_sim = 0;
static uint8_t sntp_inited = 0;                     //SNTP初始化标志
uint64_t sys_unix_ms= 0;                            //系统毫秒对时
static volatile uint8_t hb_lost_cnt = 0;            //心跳连续丢失计数（0=正常，累计3次断开重连）
static uint32_t last_hb_tick = 0;                   //心跳计时
static ip4_addr_t  g_server_ip;                     //上位机业务服务器IP（动态保存）
NetConfig_t g_net_cfg;                              //网络配置结构体（固化到Flash）；OLED网络设置页可见
volatile uint32_t g_net_cfg_ver = 0U;               //网络配置版本号：配网报文改写 g_net_cfg 时++，供 OLED 网络设置页检测外部变更
struct fdb_kvdb net_kvdb;                           //网络独立数据库句柄
struct fdb_kvdb reboot_kvdb;                        //独立重启KV库
TaskOrderInfo_t g_task_order_buf[TASK_DATA_MAX];
uint16_t g_task_order_cnt = 0;                      //记录当前有效元素个数
TaskBindInfo_t g_tcp_task_bind = {0};
volatile uint8_t g_force_stop_task = 0;             //强制停止标记
char g_stop_target_task_id[48] = {0};               //待停止的任务ID
static volatile uint8_t tcp_pending_close = 0;      // TCP异步关闭标记，避免lwIP内核阻塞互斥锁

ExecuteResultInfo_t exec_info;                      //任务结果上报
// 阀体供油策略：分次调度表 / 去重环形缓冲 / 槽3回报上下文（纯 RAM，断线不断电）
SplitTaskSched_t g_sched_list[SCHED_MAX] = {0};
DedupKey_t g_dedup_ring[DEDUP_RING_MAX] = {0};
uint8_t g_dedup_wpos = 0;
Slot3Ctx_t g_slot3_ctx = {0};
OfflineRoundSched_t g_offline_round_sched[OFFLINE_ROUND_SLOTS] = {0};   // 离线轮次计划（§6.9）：按 inj_id-1 分槽，每注油点一份、互不覆盖
uint8_t g_current_running_inj_id = 0;               // 全局记录当前正在执行注油的出油口ID，0=无任务运行
char g_device_sn[DEV_SN_STR_LEN] = {0};             //全局SN
char g_device_id[DEV_SN_STR_LEN] = {0};             //全局ID
uint8_t g_need_report_reboot_result = 0;
uint8_t g_reboot_result_reported = 0;               // 上电全局一次标记
static volatile uint8_t g_ota_result_pending = 0;   // OTA upgrade_result 待补发标志：置位才读 Flash，避免接收期间每轮抢 flash_kv_mutex
// 温湿度全局缓存，上报统一放大10倍整型
uint16_t g_sht40_temp_cache = 450;
uint16_t g_sht40_hum_cache  = 380;

// OTA 升级结果持久化结构（前置声明区需可见）
typedef struct {
    uint32_t magic;
    uint8_t  result;
    char     message[48];
    char     new_version[16];
} ota_result_blob_t;

//==== 函数前置声明（按文件内定义顺序排列） ====
// 读取芯片 UID 生成设备 SN / device_id（两者同串）
void GenerateDeviceSNFromUID(void);
// 设置 NTP 服务器地址并启动 lwIP SNTP 对时
void Lwip_SNTP_Init(const ip_addr_t *ntp_server_ip);
// printf 重定向：分块经 USART2 输出（互斥 + 临界区）
int _write(int file, char *ptr, int len);
// 打印当前网卡 IPv4 地址（调试用）
void print_local_ip(void);
// 初始化网络配置 FlashDB（netdb）并绑定线程锁
int8_t init_net_db(void);
// 上电读取 Flash 配网参数并应用 IP/掩码/网关/服务器地址
void net_config_init(void);
// 将当前配网参数固化写入 FlashDB（OLED 网络设置页可见）
void net_config_save(void);
// 初始化重启信息 FlashDB（rebootdb）并绑定线程锁
int8_t init_reboot_db(void);
// 保存主动重启标记与原因到 FlashDB
static void reboot_save_persistent_info(const char *reason);
// 上电读取并校验重启标记，输出重启原因
uint8_t reboot_load_persistent_info(char *reason_buf, size_t buf_len);
// 清除重启标记，防止重启结果重复上报
static void reboot_clear_persistent_info(void);
// TCP 连上后检查重启标记并补报重启结果
void reboot_result_check_and_report(void);
// 停/启 SNTP，强制重新发起一次 NTP 对时
void NTP_Force_Refresh(void);
// 毫秒时间戳转 YYYY-MM-DD HH:MM:SS.mmm 字符串
static void stamp_to_time(uint64_t ms_stamp, char *buf, uint16_t buf_len);
// 加锁注销回调并释放 UDP 发现 PCB
static void udp_discovery_pcb_destroy(void);
// 创建并绑定 UDP 发现 PCB（50000 端口），注册接收回调
static int8_t udp_discovery_pcb_create(void);
// UDP 发现服务线程：等 IP、广播上线、消费收包队列、异常重建 PCB
void udp_discover_task(void *arg);
// uint64 转十进制串（带缓冲区长度，防溢出）
void uint64_to_str_2(uint64_t num, char *str, size_t size);
// uint64 转十进制串（不带长度，调用方保证缓冲区）
void uint64_to_str(uint64_t num, char* str);
// 组包并 UDP 广播 device_online 上线报文
static void udp_send_device_online(struct udp_pcb *upcb, uint16_t reason);
// UDP 入站验签与分发：discover_request / config_set
static void udp_msg_process(const char *buf, const ip_addr_t *src_ip, u16_t src_port);
// lwIP UDP 收包回调：仅拷贝入队，不在回调内解析
static void udp_recv_callback(void *arg, struct udp_pcb *upcb, struct pbuf *p, const ip_addr_t *addr, u16_t port);
// 持 lwIP 核心锁优雅关闭 TCP PCB（失败回退 tcp_abort）
static void safe_tcp_close(void);
// TCP 客户端状态机：重连、20s 心跳、断连检测、结果补发
void tcp_client_task(void *arg);
// TCP 错误回调：置异步关闭标记并清空全局 PCB 引用
static void tcp_error_callback(void *arg, err_t err);
// TCP 建连回调：注册收包回调、置连接标志并发送 register
static err_t tcp_connected_cb(void *arg, struct tcp_pcb *tpcb, err_t err);
// TCP 收包回调：拼接 pbuf、交 tcp_parse_cmd、处理对端 FIN
static err_t tcp_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err);
// 填充心跳数据（运行/注油状态、当前注油口、绑定任务）
void FillHeartBeatData(HeartBeatParam_t *hb_param);
// 组包签名 heartbeat 并投递 tcp_send_queue
static void tcp_send_heartbeat(HeartBeatParam_t *p_param);
// 填充单个注油口状态（ID、故障、周期、油量等）
static void FillSingleInjectorItem(InjectorItem_t *p_item, uint16_t port_idx);
// 填充整机公共状态（运行状态、当前注油口、任务 ID）
static void FillCommonDeviceStatus(StateRespParam_t *resp_param);
// 组合公共状态 + 单口状态，供指定端口状态应答
void FillStateRespData(StateRespParam_t *resp_param, uint16_t port_idx);
// 发送单端口 state_response 状态应答
void tcp_send_state_response(StateRespParam_t *p_param);
// 一次上报全部 8 个注油口状态（req_inj_id=0）
void tcp_send_all_state_response(void);
// 判断系统就绪且空闲（SYS_MODE_READY && !is_Busy）
static inline uint8_t inject_task_allowed(void);
// 查询 (task_id, sub_index) 复合键是否已受理（防重传）
static uint8_t dedup_is_duplicate(const char *task_id, uint16_t sub_index);
// 受理成功后把 (task_id, sub_index) 写入去重环
static void dedup_mark(const char *task_id, uint16_t sub_index);
// type=3 批次按 exec_at 加入调度表，表满返回 -1
static int8_t sched_add_split_task(const TaskOrderInfo_t *p);
// 验签排序用的对象键比较（strcmp 字节序）
static int json_key_cmp(const char *a, const char *b);
// 稳定选择排序：重排单个 cJSON 对象的子键
static void json_sort_object_children(cJSON *obj);
// 递归规范化 JSON：对象按键排序、数组元素保序
static void json_sort_keys(cJSON *node);
// TCP 入站统一验签并分发下行指令（任务/状态/停止/重启/升级）
static void tcp_parse_cmd(struct tcp_pcb *tpcb, char *buf);
// TCP 连上后发送 register 注册报文（seq 复位为 1）
static void tcp_send_register(void);
// 批量组包并上报 execute_result 执行结果
void tcp_send_execute_result(ExecuteResultInfo_t *info_arr, uint16_t arr_len);
// 回复 device_reboot_ack（接受 / 拒绝 / 忙碌）
void tcp_send_device_reboot_ack(uint8_t status, const char *message, uint32_t estimated_duration);
// 回复 upgrade_ack（接受 / 拒绝 / 忙碌）
void tcp_send_upgrade_ack(uint8_t status, const char *message, uint32_t estimated_duration);
// 持久化升级前固件版本号，供 upgrade_result 使用
void tcp_store_ota_old_version(const char *ver);
// 上报升级过程 upgrade_status（未连网直接丢弃）
void tcp_report_upgrade_status(const char *status_str, const char *message);
// 内部组包并发送 upgrade_result（含新旧版本号）
static void send_upgrade_result_now(const ota_result_blob_t *b);
// 上报升级结果；未连网则缓存到 FlashDB 待补发
void tcp_report_upgrade_result(uint8_t result, const char *message);
// TCP 连上后补发缓存的 upgrade_result 并清缓存
void upgrade_result_check_and_report(void);
// 上报主动重启完成结果（含原因与 uptime）
void tcp_send_device_reboot_result(uint8_t result, const char *message, const char *reason, uint32_t uptime);
// 统一封装失败 execute_result 上报（错误码 + 描述）
static void tcp_report_fail(const char *task_id, uint8_t inj_id, uint8_t err_code, const char *err_msg);
// 分次批次超时丢弃上报（错误码12 + 描述，带回 sub_index/sub_total 供网关定位批次）
static void tcp_report_split_timeout(const SplitTaskSched_t *s);
// 消费 xTcpTaskQueue：校验就绪/忙、更新配置、投递注油任务
void TCP_task_processing_task(void *argument);
// 周期 NTP 对时与 RTC 偏差校正，并采集 SHT40 温湿度缓存
void TimeSyncTask(void *arg);
// 消费重启命令队列：忙碌则拒绝，否则存标记后复位重启
void vRebootTask(void *pvParameters);
// 消费 tcp_send_queue 统一发 TCP 报文，含拥塞丢弃保护
void tcp_sender_task(void *arg);
// 100ms 调度：type=3 批次到点执行 + 离线整轮周期注油
void task_scheduler_task(void *argument);
// 【通讯测试模式】模拟注油任务：消费槽3，延时后按真实协议回报 execute_result（线程已启用）
void test_oil_filling_task(void *arg);

// STM32H7 UID基地址
//#define UID_BASE 0x1FF1E800

/**
 * @brief 读取芯片 UID 生成设备 SN / device_id（两者同串）
 */
void GenerateDeviceSNFromUID(void)
{
    uint8_t uid[12];
    // 读取完整12字节芯片唯一ID
    for(uint8_t i = 0; i < 12; i++)
    {
        uid[i] = *((volatile uint8_t *)(UID_BASE + i));
    }

    snprintf(g_device_sn, sizeof(g_device_sn),
             "%02X%02X%02X%02X%02X%02X",
             uid[5], uid[4], uid[3], uid[2], uid[1], uid[0]);
    // ID与SN共用同一串
    strcpy(g_device_id, g_device_sn);

    LOG_NET("Chip full UID: %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X %02X",
        uid[0],uid[1],uid[2],uid[3],uid[4],uid[5],uid[6],uid[7],uid[8],uid[9],uid[10],uid[11]);
    LOG_NET("Auto generate DEVICE_SN: %s", g_device_sn);
    LOG_NET("Auto generate DEVICE_ID: %s", g_device_id);
}


/**
 * @brief 设置 NTP 服务器地址并启动 lwIP SNTP 对时
 * @param ntp_server_ip NTP 服务器 IP 地址
 */
void Lwip_SNTP_Init(const ip_addr_t *ntp_server_ip)
{
    sntp_setserver(0, ntp_server_ip); //标准入参：序号+ip_addr_t指针
    // 2.开启SNTP
    sntp_init();
}


/**
 * @brief printf 重定向：分块经 USART2 输出（互斥 + 临界区）
 * @param file 文件描述符（未使用）
 * @param ptr 待输出数据缓冲区
 * @param len 待输出字节数
 * @retval 实际输出的字节数（等于 len）
 */
int _write(int file, char *ptr, int len)
{
    if (uart_mutex == NULL) return len; // 锁未初始化时直接发送

    osMutexAcquire(uart_mutex, osWaitForever);
    // 临时屏蔽SysTick滴答中断，彻底杜绝抢占UART阻塞收发
    taskENTER_CRITICAL();
    uint16_t idx = 0;
    const uint16_t chunk_size = 128; // 每次最多发128字节，远小于UART FIFO压力
    while (idx < len)
    {
        uint16_t send_len = (len - idx) > chunk_size ? chunk_size : (len - idx);
        HAL_UART_Transmit(&huart2, (uint8_t *)(ptr + idx), send_len, HAL_MAX_DELAY);
        idx += send_len;
    }
    // 恢复SysTick滴答中断
    taskEXIT_CRITICAL();
    osMutexRelease(uart_mutex);
    return len;
}


/**
 * @brief 打印当前网卡 IPv4 地址（调试用）
 */
void print_local_ip(void)
{
    char ip_buf[16];
    ipaddr_ntoa_r(&gnetif.ip_addr, ip_buf, sizeof(ip_buf));
    LOG_NET("Local IP: %s", ip_buf);
}


/**
 * @brief 初始化网络配置 FlashDB（netdb）并绑定线程锁
 * @retval 0=初始化成功 -1=失败
 */
int8_t init_net_db(void)
{
    fdb_err_t result;
    struct fdb_default_kv default_kv = {0};

    fdb_kvdb_control(&net_kvdb, FDB_KVDB_CTRL_SET_LOCK, (void *)lock);
    fdb_kvdb_control(&net_kvdb, FDB_KVDB_CTRL_SET_UNLOCK, (void *)unlock);

    result = fdb_kvdb_init(&net_kvdb, "netdb", "ef_kvdb2", &default_kv, NULL);

    if(result != FDB_NO_ERR) {
        LOG_NET("ETH database initialization failed, err=%d", result);
        return -1;
    }
    LOG_NET("ETH database initialization successful");
    return 0;
}


/**
 * @brief 上电读取 Flash 配网参数并应用 IP/掩码/网关/服务器地址
 */
void net_config_init(void)
{
    struct fdb_blob blob_obj;
    fdb_blob_t blob = &blob_obj;

    memset(&g_net_cfg, 0, sizeof(NetConfig_t));

    blob->buf = (uint8_t *)&g_net_cfg;
    blob->size = sizeof(NetConfig_t);

    size_t len = fdb_kv_get_blob(&net_kvdb, "net_cfg", blob);

    if(len == sizeof(NetConfig_t) && g_net_cfg.configured == 1)
    {
        ip4_addr_t ip, mask, gw, srv_ip;
        IP4_ADDR(&ip,       g_net_cfg.ip[0],        g_net_cfg.ip[1],
                            g_net_cfg.ip[2],        g_net_cfg.ip[3]);
        IP4_ADDR(&mask,     g_net_cfg.netmask[0],   g_net_cfg.netmask[1],
                            g_net_cfg.netmask[2],   g_net_cfg.netmask[3]);
        IP4_ADDR(&gw,       g_net_cfg.gateway[0],   g_net_cfg.gateway[1],
                            g_net_cfg.gateway[2],   g_net_cfg.gateway[3]);
        IP4_ADDR(&srv_ip,   g_net_cfg.server_ip[0], g_net_cfg.server_ip[1],
                            g_net_cfg.server_ip[2], g_net_cfg.server_ip[3]);

        netif_set_ipaddr(&gnetif, &ip);
        netif_set_netmask(&gnetif, &mask);
        netif_set_gw(&gnetif, &gw);

        autoip_stop(&gnetif);
        netif_set_down(&gnetif);
        netif_set_up(&gnetif);

        gnetif.flags |= NETIF_FLAG_BROADCAST;

        g_server_ip = srv_ip;
        g_network_configured = 1;
        LOG_NET("Flash loading network configuration succeeded, TCP started");
        if(sntp_inited == 0)
        {
            Lwip_SNTP_Init(&g_server_ip);
            sntp_inited = 1;
        }
    }
    else
    {
        autoip_start(&gnetif);
        g_network_configured = 0;
        LOG_NET("Not connected to the network, starting UDP broadcast");
        ip_addr_t default_ntp_ip;
        IP4_ADDR(&default_ntp_ip,192,168,0,10);
        if(sntp_inited == 0)
        {
            Lwip_SNTP_Init(&default_ntp_ip);
            sntp_inited = 1;
            LOG_NET("AutoIP OK, start SNTP");
        }
    }
}


/**
 * @brief 将当前配网参数固化写入 FlashDB
 */
void net_config_save(void)
{
    g_net_cfg.configured = 1;

    struct fdb_blob blob_obj;
    fdb_blob_t blob = &blob_obj;
    blob->buf = (uint8_t *)&g_net_cfg;
    blob->size = sizeof(NetConfig_t);

    fdb_kv_set_blob(&net_kvdb, "net_cfg", blob);

    LOG_NET("The distribution network parameters have been saved to Flash");
}


/**
 * @brief 初始化重启信息 FlashDB（rebootdb）并绑定线程锁
 * @retval 0=初始化成功 -1=失败
 */
int8_t init_reboot_db(void)
{
    fdb_err_t result;
    struct fdb_default_kv default_kv = {0};

    fdb_kvdb_control(&reboot_kvdb, FDB_KVDB_CTRL_SET_LOCK, (void *)lock);
    fdb_kvdb_control(&reboot_kvdb, FDB_KVDB_CTRL_SET_UNLOCK, (void *)unlock);

    // 绑定分区 ef_kvdb3
    result = fdb_kvdb_init(&reboot_kvdb, "rebootdb", "ef_kvdb3", &default_kv, NULL);

    if(result != FDB_NO_ERR) {
        LOG_NET("Reboot database initialization failed, err=%d\r\n", result);
        return -1;
    }
    LOG_NET("Reboot database initialization successful");
    return 0;
}


/**
 * @brief 保存主动重启标记与原因到 FlashDB
 * @param reason 重启原因字符串
 */
static void reboot_save_persistent_info(const char *reason)
{
    RebootPersistentInfo_t info = {0};
    struct fdb_blob blob_obj;
    fdb_blob_t blob = &blob_obj;

    info.magic = REBOOT_MAGIC_NUM;
    strncpy(info.reason, reason, sizeof(info.reason) - 1);
    info.reason[sizeof(info.reason) - 1] = '\0';

    blob->buf = (uint8_t *)&info;
    blob->size = sizeof(RebootPersistentInfo_t);
    taskENTER_CRITICAL();
    fdb_err_t err = fdb_kv_set_blob(&reboot_kvdb, KV_KEY_REBOOT_INFO, blob);
    taskEXIT_CRITICAL();
    if (err != FDB_NO_ERR) {
        LOG_NET("Failed to save reboot info, err=%d. Abort reboot.\r\n", err);
        return;
    }

    // 写入完成主动解锁
    LOG_NET("Reboot persistent info saved, reason:%s\r\n", reason);
}


/**
 * @brief 上电读取并校验重启标记，输出重启原因
 * @param reason_buf 输出原因缓冲区
 * @param buf_len 缓冲区长度
 * @retval 1=存在主动重启标记 0=无有效标记
 */
uint8_t reboot_load_persistent_info(char *reason_buf, size_t buf_len)
{
    RebootPersistentInfo_t info = {0};
    struct fdb_blob blob_obj;
    fdb_blob_t blob = &blob_obj;
    blob->buf = (uint8_t *)&info;
    blob->size = sizeof(RebootPersistentInfo_t);

    // 返回值是读到的字节长度，不是错误码
    size_t read_len = fdb_kv_get_blob(&reboot_kvdb, KV_KEY_REBOOT_INFO, blob);

    // 情况1：读取长度为0 → 不存在key / CRC/长度校验损坏
    if(read_len == 0)
    {
        LOG_NET("reboot_info KV empty or length/crc error, delete damaged kv\r\n");
        fdb_kv_del(&reboot_kvdb, KV_KEY_REBOOT_INFO);
        return 0;
    }

    // 情况2：读出长度正常，但magic校验不匹配
    if(info.magic != REBOOT_MAGIC_NUM)
    {
        LOG_NET("reboot_info magic invalid, delete kv\r\n");
        fdb_kv_del(&reboot_kvdb, KV_KEY_REBOOT_INFO);
        return 0;
    }

    // 数据正常拷贝
    strncpy(reason_buf, info.reason, buf_len - 1);
    reason_buf[buf_len - 1] = '\0';
    return 1;
}


/**
 * @brief 清除重启标记，防止重启结果重复上报
 */
static void reboot_clear_persistent_info(void)
{
    fdb_kv_del(&reboot_kvdb, KV_KEY_REBOOT_INFO);
    LOG_NET("Reboot persistent info cleared\r\n");
}


/**
 * @brief TCP 连上后检查重启标记并补报重启结果
 */
void reboot_result_check_and_report(void)
{
    char reason_buf[64] = {0};
    uint8_t is_active_reboot = reboot_load_persistent_info(reason_buf, sizeof(reason_buf));

    if(is_active_reboot)
    {
        uint32_t uptime_sec = HAL_GetTick() / 1000U;
        tcp_send_device_reboot_result(0, "reboot_success", reason_buf, uptime_sec);
        LOG_NET("Report reboot success, reason:%s, uptime:%lus\r\n", reason_buf, uptime_sec);
        // 上报完成清除标记，避免重复上报
        reboot_clear_persistent_info();
    }
}


extern u8_t sntp_enabled(void);
/**
 * @brief 停/启 SNTP，强制重新发起一次 NTP 对时
 */
void NTP_Force_Refresh(void)//快速手动刷新
{
    if(g_network_configured == 0)
    {
        LOG_NET("NTP skip: network not ready\r\n");
        return;
    }
    sys_unix_ms = 0U;
    if(sntp_enabled() != 0U)
    {
        sntp_stop();
    }
    sntp_init();
}


/**
 * @brief 毫秒时间戳转 YYYY-MM-DD HH:MM:SS.mmm 字符串
 * @param ms_stamp Unix 毫秒时间戳
 * @param buf 输出格式化时间字符串
 * @param buf_len 输出缓冲区长度（≥22）
 */
static void stamp_to_time(uint64_t ms_stamp, char *buf, uint16_t buf_len)
{
    if(buf == NULL || buf_len < 22)
    {
        if(buf) buf[0] = '\0';
        return;
    }
    uint64_t sec = ms_stamp / 1000;
    uint32_t ms  = (uint32_t)(ms_stamp % 1000);
    time_t t = (time_t)sec;
    struct tm *tm_t = localtime(&t);
    if(tm_t == NULL)
    {
        buf[0] = '\0';
        return;
    }

    snprintf(buf, buf_len, "%04d-%02d-%02d %02d:%02d:%02d.%03d",
        tm_t->tm_year + 1900,
        tm_t->tm_mon + 1,
        tm_t->tm_mday,
        tm_t->tm_hour,
        tm_t->tm_min,
        tm_t->tm_sec,
        (int)ms);
}


/**
 * @brief 加锁注销回调并释放 UDP 发现 PCB
 */
static void udp_discovery_pcb_destroy(void)
{
    if(udp_pcb_mutex == NULL) return;
    osMutexAcquire(udp_pcb_mutex, portMAX_DELAY);
    if(g_udp_discovery_pcb != NULL)
    {
        udp_recv(g_udp_discovery_pcb, NULL, NULL); // 清空中断回调，避免野指针
        udp_remove(g_udp_discovery_pcb);
        g_udp_discovery_pcb = NULL;
        LOG_NET("UDP old PCB destroyed");
    }
    osMutexRelease(udp_pcb_mutex);
}


/**
 * @brief 创建并绑定 UDP 发现 PCB（50000 端口），注册接收回调
 * @retval 0=创建成功 -1=失败
 */
static int8_t udp_discovery_pcb_create(void)
{
    udp_discovery_pcb_destroy(); // 先销毁旧实例
    osMutexAcquire(udp_pcb_mutex, portMAX_DELAY);

    gnetif.flags |= NETIF_FLAG_BROADCAST;

    struct udp_pcb *new_pcb = udp_new();
    if(new_pcb == NULL)
    {
        LOG_NET("udp_new() failed, pcb pool exhausted");
        osMutexRelease(udp_pcb_mutex);
        return -1;
    }

    err_t bind_ret = udp_bind(new_pcb, IP_ADDR_ANY, UDP_LISTEN_PORT);
    if(bind_ret != ERR_OK)
    {
        LOG_NET("udp_bind fail, err:%d", bind_ret);
        udp_remove(new_pcb);
        osMutexRelease(udp_pcb_mutex);
        return -1;
    }

    new_pcb->so_options |= SOF_BROADCAST;
    gnetif.flags |= NETIF_FLAG_BROADCAST;// 开启网口广播权限
    udp_recv(new_pcb, udp_recv_callback, NULL);

    g_udp_discovery_pcb = new_pcb;

    LOG_NET("UDP PCB create success, port:%d", new_pcb->local_port);
    LOG_NET("SOF_BROADCAST:%s netif_flags:0x%08X",
        (new_pcb->so_options & SOF_BROADCAST) ? "YES" : "NO", gnetif.flags);

    osMutexRelease(udp_pcb_mutex);
    return 0;
}


/**
 * @brief UDP 发现服务线程：等 IP、广播上线、消费收包队列、异常重建 PCB
 * @param arg FreeRTOS 线程参数（未使用）
 * @note 监听上位机UDP广播发现报文，回复设备信息
 * 仅开启广播接收，AutoIP模式无法使用组播
 */
void udp_discover_task(void *arg)
{
    UdpMsgTypeDef udp_msg;
    ip4_addr_t local_ip;
    ip4_addr_t last_valid_ip = IPADDR4_INIT(0);
    
    while(1)
    {
        local_ip = *netif_ip4_addr(&gnetif);
        if(!ip4_addr_isany(&local_ip))
        {
            last_valid_ip = local_ip;
            break;
        }
        LOG_NET("Waiting for auto link ip...");
        osDelay(1000);
    }
    print_local_ip();
    LOG_NET("Valid IP obtained, start UDP service");

    // 初始化创建UDP PCB，赋值全局句柄
    if(udp_discovery_pcb_create() == 0)
    {
        osDelay(3000);
        osMutexAcquire(udp_pcb_mutex, portMAX_DELAY);
        udp_send_device_online(g_udp_discovery_pcb,0);
        osMutexRelease(udp_pcb_mutex);
    }
    else
    {
        LOG_NET("udp_new() failed, no pcb available!");
    }

    while(1)
    {
        //osDelay(2000);
        // const char *pure_json_buf_2 = "{\"domain\":\"FACTORY_OIL\",\"gateway_mac\":\"1a:f5:79:d4:5e:32\",\"seq\":1,\"ts\":1776996714,\"type\":\"discover_request\"}";
        
        // LOG_NET("Sorted JSON: %s\r\n", pure_json_buf_2);
        // LOG_NET("Sorted JSON Length: %lu\r\n", (unsigned long)strlen(pure_json_buf_2));
        // uint8_t gw_calc_hash[32] = {0};

        // hmac_sha256_init(&hmac, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
        // hmac_sha256_update(&hmac, (const uint8_t *)pure_json_buf_2, strlen(pure_json_buf_2));
        // hmac_sha256_final(&hmac, gw_calc_hash);

        // char gw_calc_sign[9] = {0};
        // snprintf(gw_calc_sign, sizeof(gw_calc_sign), "%02X%02X%02X%02X",
        //         gw_calc_hash[0], gw_calc_hash[1],
        //         gw_calc_hash[2], gw_calc_hash[3]);
        // LOG_NET("Calc sign: %s\r\n", gw_calc_sign);
        // 1. 读取当前网卡IP，对比上一次缓存IP，判断是否变更

        if(xQueueReceive(udp_msg_queue, &udp_msg, pdMS_TO_TICKS(100)) == pdPASS)
        {
            // 防护1：PCB被销毁/重建时为空，直接跳过，防止野指针传入udp_msg_process
            if(g_udp_discovery_pcb == NULL)
            {
                LOG_NET("UDP PCB invalid, skip this udp packet");
                continue;
            }
            // 防护2：互斥锁保护PCB，中断回调与任务线程并发操作lwIP资源
            osMutexAcquire(udp_pcb_mutex, portMAX_DELAY);
            udp_msg_process(udp_msg.data, &udp_msg.src_ip, udp_msg.src_port);
            osMutexRelease(udp_pcb_mutex);
        }

        ip4_addr_t curr_ip = *netif_ip4_addr(&gnetif);
        uint8_t ip_changed = !ip4_addr_cmp(&curr_ip, &last_valid_ip);
        uint8_t ip_valid = !ip4_addr_isany(&curr_ip);
        uint8_t need_rebuild = 0;

        if(ip_changed)
        {
            LOG_NET("Local IP changed, mark UDP rebuild");
            need_rebuild = 1;
            last_valid_ip = curr_ip;
            print_local_ip();
        }

        // IP无效，销毁UDP等待
        if(!ip_valid)
        {
            udp_discovery_pcb_destroy();
            osDelay(1000);
            continue;
        }

        // IP变更执行重建
        if(need_rebuild)
        {
            udp_discovery_pcb_destroy();
            osDelay(800);
            if(udp_discovery_pcb_create() == 0)
            {
                osDelay(3000);
                osMutexAcquire(udp_pcb_mutex, portMAX_DELAY);
                udp_send_device_online(g_udp_discovery_pcb,0);
                osMutexRelease(udp_pcb_mutex);
            }
            else
            {
                LOG_NET("UDP PCB create failed, retry after 2s");
                osDelay(2000);
                continue;
            }
        }

        //循环读取 PHY 链路状态
        // int32_t link = LAN8742_GetLinkState(&LAN8742);
        // uint32_t flags = gnetif.flags;
        // LOG_NET("LinkState:%d, NetIfFlags:0x%08X\r\n", link, flags);
        // osDelay(10000);
    }
}


/**
 * @brief uint64 转十进制串（带缓冲区长度，防溢出）
 * @param num 待转换的 64 位整数
 * @param str 输出字符串缓冲区
 * @param size 输出缓冲区大小
 */
void uint64_to_str_2(uint64_t num, char *str, size_t size) {
    if (size == 0) return;  // 没有空间可写
    if (size == 1) {
        str[0] = '\0';
        return;
    }

    int i = 0;
    if (num == 0) {
        str[i++] = '0';
    } else {
        char temp[21];  // 64位十进制最多20位
        int j = 0;
        while (num > 0) {
            temp[j++] = (num % 10) + '0';
            num /= 10;
        }
        // 倒序复制，但不超过 size-1
        while (j > 0 && i < (int)size - 1) {
            str[i++] = temp[--j];
        }
    }
    str[i] = '\0';
}


/**
 * @brief uint64 转十进制串（不带长度，调用方保证缓冲区）
 * @param num 待转换的 64 位整数
 * @param str 输出字符串缓冲区（调用方保证 ≥21 字节）
 */
void uint64_to_str(uint64_t num, char* str) {
    int i = 0;
    if (num == 0) {
        str[i++] = '0';
    } else {
        char temp[21]; 
        int j = 0;
        while (num > 0) {
            temp[j++] = (num % 10) + '0';
            num /= 10;
        }
        // 倒序复制
        while (j > 0) {
            str[i++] = temp[--j];
        }
    }
    str[i] = '\0'; 
}


/**
 * @brief 组包并 UDP 广播 device_online 上线报文
 * @param upcb UDP PCB 句柄
 * @param reason 上线原因码
 */
static void udp_send_device_online(struct udp_pcb *upcb, uint16_t reason)
{
    // 加锁保护PCB与pbuf分配
    osMutexAcquire(udp_pcb_mutex, portMAX_DELAY);
    if(upcb == NULL) 
    {
        osMutexRelease(udp_pcb_mutex);
        return;
    }
    // 网卡未就绪直接退出，防止IP接口非法访问
    if( !(gnetif.flags & NETIF_FLAG_UP) )
    {
        LOG_NET("netif not up, skip udp online broadcast\r\n");
        osMutexRelease(udp_pcb_mutex);
        return;
    }
    gnetif.flags |= NETIF_FLAG_BROADCAST;// 确保广播权限

    cJSON *root = cJSON_CreateObject();
    uint64_t ts = Get_Unix_Second();
    char mac_str[32] = {0};
    uint8_t *mac = gnetif.hwaddr;

    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    memset(sign_buf_online, 0, sizeof(sign_buf_online));
    char ts_online_str[21] = {0};
    uint64_to_str(ts, ts_online_str);
    
    const char *boot_str;
    int boot_json;
    if(g_network_configured)
    {
        boot_str  = "true";
        boot_json  = cJSON_True;
    }
    else
    {
        boot_str  = "false";
        boot_json  = cJSON_False;
    }
    g_udp_seq=1;//UDP序列号上电重置，避免与历史遗留数据冲突导致误判
    // 签名原文（保持原有字典序不变）
    snprintf(sign_buf_online, sizeof(sign_buf_online)-1,
            "{\"cur_ip\":\"%s\",\"firmware_ver\":\"%s\",\"is_reboot\":%s,\"mac\":\"%s\",\"model\":\"%s\",\"reason\":%d,\"seq\":%lu,\"sn\":\"%s\",\"ts\":%s,\"type\":\"%s\"}",
            ip4addr_ntoa(netif_ip4_addr(&gnetif)),
            DEVICE_FW_VER,
            boot_str,
            mac_str,
            DEVICE_MODEL,
            reason,
            (unsigned long)g_udp_seq,
            g_device_sn,
            ts_online_str,
            "device_online");
    //打印签名校验原文，调试用
    // LOG_NET("UDP Sorted device_online JSON:\r\n%s\r\n", sign_buf_online);
    uint8_t hash[32] = {0};
    HMAC_SHA256_CTX hmac;
    hmac_sha256_init(&hmac, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac, (const uint8_t *)sign_buf_online, strlen(sign_buf_online));
    hmac_sha256_final(&hmac, hash);

    char sign_str[9] = {0};
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X",
             hash[0], hash[1], hash[2], hash[3]);

    // 组装完整报文
    cJSON_AddStringToObject(root, "type", "device_online");
    cJSON_AddStringToObject(root, "mac", mac_str);
    cJSON_AddStringToObject(root, "sn", g_device_sn);
    cJSON_AddStringToObject(root, "model", DEVICE_MODEL);
    cJSON_AddStringToObject(root, "firmware_ver", DEVICE_FW_VER);
    cJSON_AddStringToObject(root, "cur_ip", ip4addr_ntoa(netif_ip4_addr(&gnetif)));
    cJSON_AddBoolToObject(root, "is_reboot", boot_json);//true=重启，false=首次上电
    cJSON_AddNumberToObject(root, "reason", reason);//0-上电，1-看门狗，2-软件重启（目前统一暂为0）
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddNumberToObject(root, "seq", g_udp_seq);
    cJSON_AddStringToObject(root, "sign", sign_str);

    char *str = cJSON_PrintUnformatted(root);
    if(str)
    {
        LOG_NET("UDP Send JSON:\r\n%s\r\n", str);
        uint16_t json_len = strlen(str);
        uint16_t send_len = json_len + 1;  // +1 存换行符
        struct pbuf *p_tx = pbuf_alloc(PBUF_TRANSPORT, send_len, PBUF_POOL);
        if(send_len > 1472)
        {
            LOG_NET("udp json too long, drop\r\n");
            cJSON_PortFree(str);
            cJSON_Delete(root);
            osMutexRelease(udp_pcb_mutex);
            return;
        }
        if(p_tx != NULL)
        {

            memcpy(p_tx->payload, str, json_len);
            ((uint8_t *)p_tx->payload)[json_len] = '\n'; // 追加换行
            // UDP 广播发送（对应上位机发现端口 UDP_LISTEN_PORT）
            err_t ret = udp_sendto(upcb, p_tx, IP_ADDR_BROADCAST, UDP_LISTEN_PORT);
            LOG_NET("UDP device_online send status:%d\r\n", ret);
            pbuf_free(p_tx);
        }
        else
        {
            // 内存池不足日志
            LOG_NET("pbuf alloc failed, pool empty\r\n");
        }
        cJSON_PortFree(str);
        g_udp_seq++;
    }
    cJSON_Delete(root);
    osMutexRelease(udp_pcb_mutex);
}


/**
 * @brief UDP 入站验签与分发：discover_request / config_set
 * @param buf 收到的 JSON 报文字符串
 * @param src_ip 发送方 IP 地址
 * @param src_port 发送方 UDP 端口
 */
static void udp_msg_process(const char *buf, const ip_addr_t *src_ip, u16_t src_port)
{ 
    HMAC_SHA256_CTX hmac;
    LOG_NET("UDP Recv JSON:\r\n%s\r\n", buf);
    cJSON *root = cJSON_Parse(buf);
    if(root == NULL) return;

    cJSON *type = cJSON_GetObjectItem(root, "type");
    if(!type)
    {
        cJSON_Delete(root);
        return;
    }

    // 设备发现请求
    if(strcmp(type->valuestring, "discover_request") == 0)
    {
        cJSON *domain          = cJSON_GetObjectItem(root, "domain");
        cJSON *gateway_mac     = cJSON_GetObjectItem(root, "gateway_mac");
        cJSON *ts              = cJSON_GetObjectItem(root, "ts");
        cJSON *seq             = cJSON_GetObjectItem(root, "seq");
        cJSON *sign            = cJSON_GetObjectItem(root, "sign");

        if(!domain || domain->type != cJSON_String)            goto udp_task_err;
        if(!gateway_mac || gateway_mac->type != cJSON_String)  goto udp_task_err;
        if(!ts || ts->type != cJSON_Number)                    goto udp_task_err;
        if(!seq || seq->type != cJSON_Number)                  goto udp_task_err;
        if(!sign || sign->type != cJSON_String)                goto udp_task_err;

        if(strcmp(domain->valuestring, "FACTORY_OIL") != 0)    goto udp_task_err;

        // 时间戳校验：与当前时间差 <60秒
        uint64_t now_ts = Get_Unix_Second();
        int64_t  time_diff = llabs((int64_t)now_ts - (int64_t)ts->valuedouble);
        if (time_diff > TIME_VALID_SEC)  
        {
            LOG_NET("Time verification failed!\r\n");
            // goto udp_task_err;
        }
        uint32_t curr_gw_seq = (uint32_t)seq->valuedouble;
         if(curr_gw_seq == g_last_cfg_seq )
         {
            LOG_NET("Sequence number verification failed!\r\n");
            // goto udp_task_err;   
         } 
        g_last_cfg_seq = curr_gw_seq;


        memset(sign_buf_req, 0, sizeof(sign_buf_req));
        char ts_str[21] = {0};
        uint64_t ts_num = (uint64_t)ts->valuedouble;
        uint64_to_str(ts_num, ts_str);

        // 按键名字典序构造无sign原始JSON
        snprintf(sign_buf_req, sizeof(sign_buf_req)-1,
            "{\"domain\":\"%s\",\"gateway_mac\":\"%s\",\"seq\":%lu,\"ts\":%s,\"type\":\"%s\"}",
            domain->valuestring,
            gateway_mac->valuestring,
            (unsigned long)curr_gw_seq,
            ts_str,
            "discover_request");

        //LOG_NET("UDP Sorted discover_request JSON:\r\n%s\r\n", sign_buf_req);

        uint8_t gw_calc_hash[32] = {0};
        hmac_sha256_init(&hmac, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
        hmac_sha256_update(&hmac, (const uint8_t *)sign_buf_req, strlen(sign_buf_req));
        hmac_sha256_final(&hmac, gw_calc_hash);

        char gw_calc_sign[9] = {0};
        snprintf(gw_calc_sign, sizeof(gw_calc_sign), "%02X%02X%02X%02X",
                gw_calc_hash[0], gw_calc_hash[1],
                gw_calc_hash[2], gw_calc_hash[3]);
        //LOG_NET("Calc discover_request sign: %s\r\n", gw_calc_sign);      
        //签名不匹配 → 非法报文
        if (strcmp(sign->valuestring, gw_calc_sign) != 0) {
             LOG_NET("sign check failed!\r\nExpected: %s, Actual: %s\r\n", gw_calc_sign, sign->valuestring);
             goto udp_task_err;
        }

        {
            cJSON *resp = cJSON_CreateObject();
            uint8_t *mac_addr = gnetif.hwaddr;
            char mac_str[32];
            snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
                    mac_addr[0], mac_addr[1], mac_addr[2],
                    mac_addr[3], mac_addr[4], mac_addr[5]);
            cJSON_AddStringToObject(resp, "type", "discover_response");
            cJSON_AddStringToObject(resp, "mac", mac_str);
            cJSON_AddStringToObject(resp, "sn", g_device_sn);
            cJSON_AddStringToObject(resp, "model", DEVICE_MODEL);
            cJSON_AddStringToObject(resp, "firmware_ver", DEVICE_FW_VER);
            cJSON_AddStringToObject(resp, "cur_ip", ip4addr_ntoa(netif_ip4_addr(&gnetif)));

            uint64_t real_ts = Get_Unix_Second();
            cJSON_AddNumberToObject(resp, "ts", real_ts);
            //cJSON_AddNumberToObject(resp, "ts", ts_num+20);//调试阶段使用发送来的时间戳
            cJSON_AddNumberToObject(resp, "seq", g_udp_seq);

            memset(sign_buf_resp, 0, sizeof(sign_buf_resp));
            char ts_buf[21] = {0};
            uint64_to_str(real_ts, ts_buf);
            // uint64_to_str(ts_num+20, ts_buf);//调试阶段使用发送来的时间戳

            snprintf(sign_buf_resp, sizeof(sign_buf_resp)-1,
                "{\"cur_ip\":\"%s\",\"firmware_ver\":\"%s\",\"mac\":\"%s\",\"model\":\"%s\",\"seq\":%u,\"sn\":\"%s\",\"ts\":%s,\"type\":\"%s\"}",
                ip4addr_ntoa(netif_ip4_addr(&gnetif)),
                DEVICE_FW_VER,
                mac_str,
                DEVICE_MODEL,
                (unsigned int)g_udp_seq,
                g_device_sn,
                ts_buf,
                "discover_response"
            );
            //LOG_NET("UDP Sorted discover_response JSON:\r\n%s\r\n", sign_buf_resp);

            uint8_t sha256_result[32] = {0};
            hmac_sha256_init(&hmac, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
            hmac_sha256_update(&hmac, (const uint8_t *)sign_buf_resp, strlen(sign_buf_resp));
            hmac_sha256_final(&hmac, sha256_result);

            char sign_str[9] = {0};
            snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X",
                    sha256_result[0],
                    sha256_result[1],
                    sha256_result[2],
                    sha256_result[3]);
            LOG_NET("Calc discover_response sign: %s\r\n", sign_str);  

            cJSON_AddStringToObject(resp, "sign", sign_str);

            char *json_reply = cJSON_PrintUnformatted(resp);
            if(json_reply != NULL)
            {
                LOG_NET("UDP Send JSON:\r\n%s\r\n", json_reply);
                uint16_t json_len = strlen(json_reply);
                uint16_t send_len = json_len + 1;// JSON + \n 总长度
                // 按总发送长度分配pbuf
                 osMutexAcquire(udp_pcb_mutex, portMAX_DELAY);
                struct pbuf *p_tx = pbuf_alloc(PBUF_TRANSPORT, send_len, PBUF_POOL);
                if(p_tx != NULL)
                {
                    memcpy(p_tx->payload, json_reply, json_len);
                    ((uint8_t *)p_tx->payload)[json_len] = '\n';// 补换行
                    err_t ret = udp_sendto(g_udp_discovery_pcb, p_tx, IP_ADDR_BROADCAST, UDP_LISTEN_PORT);
                    LOG_NET("UDP send status:%d\r\n", ret);
                    pbuf_free(p_tx);
                }
                osMutexRelease(udp_pcb_mutex);
                cJSON_PortFree(json_reply);
                g_udp_seq++;
            }
            cJSON_Delete(resp);
        }
    }
    // UDP接收配网配置报文
    else if(strcmp(type->valuestring, "config_set") == 0)
    {
        cJSON *target_mac  = cJSON_GetObjectItem(root, "target_mac");
        cJSON *target_sn   = cJSON_GetObjectItem(root, "target_sn");
        cJSON *ip          = cJSON_GetObjectItem(root, "ip");
        cJSON *netmask     = cJSON_GetObjectItem(root, "netmask");
        cJSON *gateway     = cJSON_GetObjectItem(root, "gateway");
        cJSON *host_ip     = cJSON_GetObjectItem(root, "host_ip");
        cJSON *host_mac    = cJSON_GetObjectItem(root, "host_mac");
        cJSON *ts          = cJSON_GetObjectItem(root, "ts");
        cJSON *seq         = cJSON_GetObjectItem(root, "seq");
        cJSON *sign        = cJSON_GetObjectItem(root, "sign");

        if(!target_mac || !target_sn || !ip || !netmask || !gateway || !host_ip || !host_mac ||
            !ts || !seq || !sign)
        {
            LOG_NET("KEY value verification failed!\r\n");
            goto udp_task_err;
        }

        char local_mac[32] = {0};
        snprintf(local_mac, sizeof(local_mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                gnetif.hwaddr[0], gnetif.hwaddr[1], gnetif.hwaddr[2],
                gnetif.hwaddr[3], gnetif.hwaddr[4], gnetif.hwaddr[5]);

        if(strcmp(target_mac->valuestring, local_mac) != 0)
        {
            LOG_NET("MAC address verification failed!\r\n");
            goto udp_task_err;
        }

        if(strcmp(target_sn->valuestring, g_device_sn) != 0)
        {
            LOG_NET("SN verification failed!\r\n");
            goto udp_task_err;
        }

        uint64_t now_ts = Get_Unix_Second();
        int64_t time_diff = llabs((int64_t)now_ts - (int64_t)ts->valuedouble);
         if(time_diff > TIME_VALID_SEC)
        {
            LOG_NET("Time verification failed!\r\n");
            // goto udp_task_err;
        }

        uint32_t curr_seq = (uint32_t)seq->valuedouble;
        if(curr_seq == g_last_cfg_seq)
        {
            LOG_NET("Sequence number verification failed!\r\n");
            // goto udp_task_err;
        }
         g_last_cfg_seq = curr_seq;

        memset(sign_buf_req, 0, sizeof(sign_buf_req));
        char ts_str_config[21] = {0};
        uint64_to_str((uint64_t)ts->valuedouble, ts_str_config);

        snprintf(sign_buf_req, sizeof(sign_buf_req)-1,
            "{\"gateway\":\"%s\",\"host_ip\":\"%s\",\"host_mac\":\"%s\",\"ip\":\"%s\",\"netmask\":\"%s\",\"seq\":%lu,\"target_mac\":\"%s\",\"target_sn\":\"%s\",\"ts\":%s,\"type\":\"%s\"}",
            gateway->valuestring,
            host_ip->valuestring,
            host_mac->valuestring,
            ip->valuestring,
            netmask->valuestring,
            (unsigned long)curr_seq,
            target_mac->valuestring,
            target_sn->valuestring,
            ts_str_config,
            "config_set");


        //LOG_NET("UDP Sorted config_set JSON:\r\n%s\r\n", sign_buf_req);

        uint8_t calc_hash[32] = {0};
        hmac_sha256_init(&hmac, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
        hmac_sha256_update(&hmac, (const uint8_t *)sign_buf_req, strlen(sign_buf_req));
        hmac_sha256_final(&hmac, calc_hash);

        char calc_sign[9] = {0};
        snprintf(calc_sign, sizeof(calc_sign), "%02X%02X%02X%02X",
                calc_hash[0], calc_hash[1], 
                calc_hash[2], calc_hash[3]);

        //LOG_NET("UDP Calc config_set sign:%s\r\n", calc_sign);

        if(strcmp(sign->valuestring, calc_sign) != 0)
        {
            LOG_NET("sign check failed!\r\nExpected: %s, Actual: %s\r\n", calc_sign, sign->valuestring);
            goto udp_task_err;
        }

        ip4_addr_t ip_addr, mask_addr, gw_addr, srv_addr;
        ipaddr_aton(ip->valuestring, &ip_addr);
        ipaddr_aton(netmask->valuestring, &mask_addr);
        ipaddr_aton(gateway->valuestring, &gw_addr);
        ipaddr_aton(host_ip->valuestring, &srv_addr);

        netif_set_ipaddr(&gnetif, &ip_addr);//设置网卡本机 IPv4 地址
        netif_set_netmask(&gnetif, &mask_addr);//设置子网掩码，划定同网段范围
        netif_set_gw(&gnetif, &gw_addr);//设置网关，跨网段转发路由出口


        g_server_ip = srv_addr;
        g_network_configured = 1;

        memcpy(g_net_cfg.ip, &ip_addr.addr, 4);
        memcpy(g_net_cfg.netmask, &mask_addr.addr, 4);
        memcpy(g_net_cfg.gateway, &gw_addr.addr, 4);
        memcpy(g_net_cfg.server_ip, &srv_addr.addr, 4);

        net_config_save();
        g_net_cfg_ver++; // 通知 OLED 网络设置页：配置已被配网报文改写，需重载显示
        autoip_stop(&gnetif);// 关闭自动IP，防止篡改固定地址
        netif_set_down(&gnetif);// 重启网口让新IP正式生效
        netif_set_up(&gnetif);
        gnetif.flags |= NETIF_FLAG_BROADCAST;// 重启后再次确保广播权限
        // IP/服务端IP变更，立刻断开旧TCP
        if(tcp_pcb != NULL)
        {
            LOG_NET("Server IP changed, mark async close");
            tcp_pending_close = 1;   // 统一异步关闭，由主循环处理
            // 重置重连计时器，让重连更快触发（跳过 reconnect_interval 等待）
            reconnect_tick = HAL_GetTick() - 5000;
            // 注意：reconnect_tick 随后会被 tcp_client_task 的 pending-close 分支重置为
            // HAL_GetTick()，仅靠回拨tick无法生效，需用独立标记让重连门跳过节流
            g_fast_reconnect = 1;
        }
        LOG_NET("Distribution network successfully and Flash saved\r\n");
        print_local_ip();
        osDelay(300); // 短暂延时等待网络/IP稳定

        if(sntp_inited == 0)
        {
            Lwip_SNTP_Init(&g_server_ip);
            sntp_inited = 1;
        }
        else//已经开过sntp，IP变了重启一次
        {
            sntp_stop();
            Lwip_SNTP_Init(&g_server_ip);
            LOG_NET("SNTP updated to new server ip: %s", ip4addr_ntoa(&g_server_ip));
        }
        // IP变更后销毁旧UDP，重建UDP服务
        if(udp_pcb_mutex != NULL)
        {
            udp_discovery_pcb_destroy();
            osDelay(500);
            if(udp_discovery_pcb_create() == 0)
            {
                osDelay(3000); // 等待网络稳定
                osMutexAcquire(udp_pcb_mutex, portMAX_DELAY);
                udp_send_device_online(g_udp_discovery_pcb,2);
                osMutexRelease(udp_pcb_mutex);
            }
            else
            {
                LOG_NET("Recreate UDP PCB after config_set failed");
            }
        }
        else
        {
            LOG_NET("udp mutex not init, skip udp rebuild");
        }
    }

udp_task_err:
    cJSON_Delete(root);
}


/**
 * @brief lwIP UDP 收包回调：仅拷贝入队，不在回调内解析
 * @param arg 回调用户参数（未使用）
 * @param upcb 接收报文的 UDP PCB
 * @param p 收到的 pbuf 链
 * @param addr 上位机IP地址
 * @param port 上位机端口
 * @note 回调仅拷贝入队，不做解析运算，规避栈溢出
 */
static void udp_recv_callback(void *arg, struct udp_pcb *upcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    if(p == NULL) return;
    if(udp_msg_queue == NULL)
    {
        pbuf_free(p);
        return;
    }

    UdpMsgTypeDef msg;
    u16_t total_len = p->tot_len;
    uint16_t copy_len = total_len < sizeof(msg.data)-1 ? total_len : (sizeof(msg.data)-1);
    pbuf_copy_partial(p, msg.data, copy_len, 0);
    msg.data[copy_len] = '\0'; // 字符串结束符
    msg.len = copy_len;
    const ip4_addr_t *ipv4_addr = (const ip4_addr_t *)addr;
    msg.src_ip = *ipv4_addr;
    msg.src_port = port;

    BaseType_t ret = xQueueSend(udp_msg_queue, &msg, 0);
    if(ret != pdPASS)
    {
        LOG_NET("UDP queue full, drop udp packet, len:%u", copy_len);
    }
    pbuf_free(p);
}


//=====================================================================
/**
 * @brief 持 lwIP 核心锁优雅关闭 TCP PCB（失败回退 tcp_abort）
 */
static void safe_tcp_close(void)
{
    // 先获取lwIP核心锁，再拿tcp_send_mutex；与tcp_sender_task保持一致顺序(core->mutex)，避免死锁
    LOCK_TCPIP_CORE();
    err_t mutex_ret = osMutexAcquire(tcp_send_mutex, osWaitForever);
    if(mutex_ret != osOK)
    {
        UNLOCK_TCPIP_CORE();
        return;
    }

    // 统一释放锁标记，所有分支最终跳转到这里释放互斥锁
    do {
        if(tcp_pcb == NULL)
        {
            // PCB已经为空，无需处理，直接跳出
            break;
        }

        // 先尝试优雅关闭，让 lwIP 完成未发送数据/FIN 的发送；
        // 只有 tcp_close 无法完成时才回退到 tcp_abort，尽量减少
        // pending 在 ETH DMA 中的 pbuf 被 pcb purge 二次释放的风险。
        struct tcp_pcb *pcb = tcp_pcb;
        tcp_pcb = NULL;
        g_tcp_connected = 0;
        hb_lost_cnt = 0;

        err_t close_ret = tcp_close(pcb);
        if(close_ret != ERR_OK)
        {
            tcp_abort(pcb);
            LOG_NET("TCP tcp_close fail %d, fallback tcp_abort", (int)close_ret);
        }
        else
        {
            LOG_NET("TCP tcp_close graceful close");
        }

        LOG_NET("TCP pcb safely closed");

    } while(0);

    // 无论是否执行关闭逻辑，最终一定释放互斥锁和核心锁
    tcp_pending_close = 0;
    osMutexRelease(tcp_send_mutex);
    UNLOCK_TCPIP_CORE();

    // 清空堆积发送报文，释放堆内存（无需持有核心锁，避免阻塞tcpip线程）
    tcp_send_msg_t drop;
    uint32_t drop_count = 0;
    while(xQueueReceive(tcp_send_queue, &drop, 0) == pdPASS)
    {
        if(drop.data != NULL)
        {
            vPortFree(drop.data);
            drop_count++;
            drop.data = NULL;
        }
    }
    LOG_NET("TCP clear %lu pending send msg", drop_count);

    // 让出CPU给lwip tcpip内核线程，完成异步资源回收
    vTaskDelay(pdMS_TO_TICKS(20));
}


/**
 * @brief TCP 客户端状态机：重连、20s 心跳、断连检测、结果补发
 * @param arg FreeRTOS 线程参数（未使用）
 */
void tcp_client_task(void *arg)
{
    static uint32_t stable_tick = 0;
    const uint32_t stable_delay = 2000; // IP生效后延时2秒再连接
    const uint32_t reconnect_interval = 5000; // 失败后5秒才能再次重连

    // 上电初始化基准时间
    last_hb_tick = HAL_GetTick();

    while(1)
    {
        // ==================================================
        // 恢复旧版核心：只检查 tcp_pending_close 标记
        // 不读取 pcb->state，避免 lwIP 异步竞态
        // ==================================================
        if(tcp_pending_close)
        {
            safe_tcp_close(); // 内部已加锁
            last_hb_tick = HAL_GetTick();   // 重置心跳基准
            reconnect_tick = HAL_GetTick(); // 重置重连间隔计时
            osDelay(100);
            continue;
        }

        if(g_network_configured == 0)// 网络未配置：清空状态、断开TCP、复位所有计时
        {
            stable_tick = 0;
            reconnect_tick = 0;
            last_hb_tick = HAL_GetTick();
            safe_tcp_close(); // 统一安全关闭
            osDelay(500);
            continue;
        }

        // 已连接：定时发心跳，纯单向发送，不等待回复
        if(tcp_pcb != NULL && g_tcp_connected == 1 && g_network_configured == 1)
        {
            uint32_t now = HAL_GetTick();

            // 定时发心跳（上位机不回也发）
            if(now - last_hb_tick >= HEARTBEAT_PERIOD_MS)
            {
                last_hb_tick = now;  // 更新计时基准

                // 连续HB_LOST_MAX次心跳无任何回复 → 断开TCP，触发重连
                if(hb_lost_cnt >= HB_LOST_MAX)
                {
                    LOG_NET("Heartbeat timeout 3 times, restart TCP network!\r\n");
                    tcp_pending_close = 1;
                    continue;
                }
                else
                {
                    // 未超时，正常发送心跳
                    hb_lost_cnt++;
                    LOG_NET("Heartbeat lost count: %d/%d\r\n", hb_lost_cnt, HB_LOST_MAX);

                    // V2.8: 心跳直接在 tcp_client_task 内填充并投递（tcp_send_heartbeat 走 tcp_send_queue 非阻塞），不再经 xTimerReqQueue / timer_req_send_task 中转。
                    HeartBeatParam_t hb_data;
                    memset(&hb_data, 0, sizeof(HeartBeatParam_t));
                    FillHeartBeatData(&hb_data);
                    tcp_send_heartbeat(&hb_data);
                }
            }

            // 重启结果上报判断
            if(g_need_report_reboot_result == 1)
            {
                reboot_result_check_and_report();
                g_need_report_reboot_result = 0;
                g_reboot_result_reported = 1; // 本次上电永久锁定，不再触发
            }

            // OTA 升级结果补发：仅当 g_ota_result_pending 置位（确实缓存了待发结果）才读 Flash，
            // 平时不碰 flash_kv_mutex，避免 TFTP 接收期间每轮抢锁拖慢下载、饿死 OLED 任务
            if (g_ota_result_pending)
            {
                upgrade_result_check_and_report();
            }
        }

        if(tcp_pcb == NULL)// TCP自动重连
        {
            if(stable_tick == 0)
            {
                stable_tick    = HAL_GetTick();
                reconnect_tick = HAL_GetTick();
            }

            // 等待网络参数稳定
            uint32_t now = HAL_GetTick();
            if((now - stable_tick < stable_delay) ||
               ((now - reconnect_tick < reconnect_interval) && (g_fast_reconnect == 0)))
            {
                osDelay(100);
                continue;
            }
            g_fast_reconnect = 0; // 消费快速重连标记：本次重连跳过节流，后续恢复正常节流

            // 在lwIP核心线程保护下创建/连接PCB，防止与tcpip_thread并发操作pcb链表
            LOCK_TCPIP_CORE();
            // 二次加锁防护，防止多路径创建PCB冲突（核心锁已持有，不可再调safe_tcp_close）
            if(tcp_pcb != NULL)
            {
                UNLOCK_TCPIP_CORE();
                continue;
            }
            struct tcp_pcb *new_pcb = tcp_new();//临时变量创建，失败不污染全局
            if(new_pcb != NULL)
            {
                // 绑定错误回调
                new_pcb->errf = tcp_error_callback;

                LOG_NET("Start connect server IP:%d.%d.%d.%d PORT:%d ......\r\n",
                    ip4_addr1(&g_server_ip),
                    ip4_addr2(&g_server_ip),
                    ip4_addr3(&g_server_ip),
                    ip4_addr4(&g_server_ip),
                    TCP_SERVER_PORT);

                err_t ret = tcp_connect(new_pcb, &g_server_ip, TCP_SERVER_PORT, tcp_connected_cb);
                if(ret != ERR_OK)
                {
                    // SYN_SENT状态下tcp_close可能因发送缓存不足失败，用tcp_abort确保PCB回收
                    tcp_abort(new_pcb);
                    new_pcb = NULL;
                    g_tcp_connected = 0;
                    stable_tick = 0;
                    reconnect_tick = HAL_GetTick();
                    UNLOCK_TCPIP_CORE();
                    osDelay(1500);
                }
                else
                {
                    tcp_pcb = new_pcb;//连接请求成功再赋值全局
                    UNLOCK_TCPIP_CORE();
                }
            }
            else // tcp_new 分配失败，直接重置重连计时，等待内存池回收
            {
                LOG_NET("tcp_new() failed, out of memory!\r\n");
                reconnect_tick = HAL_GetTick();
                UNLOCK_TCPIP_CORE();
                osDelay(2000); // 强制延时2秒，给内存池回收时间
            }
        }

        osDelay(10);
    }
}


/**
 * @brief TCP 错误回调：置异步关闭标记并清空全局 PCB 引用
 * @param arg 回调用户参数（未使用）
 * @param err lwIP 错误码
 */
static void tcp_error_callback(void *arg, err_t err)
{
    (void)arg;
    // Cortex-M7单字节volatile原子写入，不使用互斥锁，不会丢失断开信号
    tcp_pending_close = 1;
    // errf返回后lwIP会立即释放该pcb，必须在此处清空全局指针，
    // 防止后续safe_tcp_close对已经释放的pcb再次调用tcp_close/tcp_abort造成HardFault/pbuf损坏
    tcp_pcb = NULL;
    g_tcp_connected = 0;
    LOG_NET("TCP error (mark async close), err:%d", err);
}


/**
 * @brief TCP 建连回调：注册收包回调、置连接标志并发送 register
 * @param arg 回调用户参数（未使用）
 * @param tpcb 已建立连接的 TCP PCB
 * @param err 连接结果错误码
 * @retval ERR_OK 或 lwIP 错误码
 */
static err_t tcp_connected_cb(void *arg, struct tcp_pcb *tpcb, err_t err)
{
    if(err != ERR_OK)
    {
        // 10ms超时锁，避免lwIP内核卡死
        if(osMutexAcquire(tcp_send_mutex, pdMS_TO_TICKS(10)) == pdPASS)
        {
            if(tpcb != NULL && tcp_pcb == tpcb)
            {
                /* lwIP 回调里 pcb 所有权已归 lwIP，用户不得再 abort/free。
                   仅清空全局引用，lwIP 会通过 errf (tcp_error_callback) 释放 pcb。 */
                tcp_pcb = NULL;
                g_tcp_connected = 0;
                hb_lost_cnt = 0;
                last_hb_tick = HAL_GetTick();
                reconnect_tick = HAL_GetTick();
            }
            osMutexRelease(tcp_send_mutex);
        }

        tcp_pending_close = 1;
        LOG_NET("TCP handshake fail, direct clean\r\n");
        return err;
    }

    // 握手成功：volatile 单变量无锁赋值，原子操作不会丢失
    tcp_pcb = tpcb;
    g_tcp_connected = 1;
    hb_lost_cnt = 0;
    last_hb_tick = HAL_GetTick();

    LOG_NET("TCP connect success!\r\n");

    // 修复：使用 lwIP 原生 API 关闭 Nagle
    tcp_nagle_disable(tpcb);

    // 注册接收回调
    tcp_recv(tpcb, tcp_recv_cb);

    // 注册发送回调（lwip内部发送通知）
    tcp_send_register();

    // 上电首次连接，上报重启信息
    if(g_reboot_result_reported == 0)
    {
        g_need_report_reboot_result = 1;
    }

    return ERR_OK;
}


/**
 * @brief TCP数据接收回调
 */
// static err_t tcp_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err)
// {
//     if(err != ERR_OK || p == NULL)
//     {
//         tcp_pending_close = 1;
//         if(p != NULL)
//         {
//             pbuf_free(p);
//         }
//         return ERR_CLSD;
//     }

//     memset(tcp_rx_buf, 0, RX_BUF_SIZE);
//     uint16_t recv_len = p->len < (RX_BUF_SIZE - 1) ? p->len : (RX_BUF_SIZE - 1);
//     memcpy(tcp_rx_buf, p->payload, recv_len);

//     tcp_parse_cmd(tpcb, tcp_rx_buf);
//     // 通知lwIP接收缓冲区已处理，释放pbuf内存
//     tcp_recved(tpcb, p->len);
//     pbuf_free(p);

//     return ERR_OK;
// }
/**
 * @brief TCP 收包回调：拼接 pbuf、交 tcp_parse_cmd、处理对端 FIN
 * @param arg 回调用户参数（未使用）
 * @param tpcb 接收数据的 TCP PCB
 * @param p 收到的 pbuf 链；NULL 表示对端 FIN
 * @param err 接收状态错误码
 * @retval ERR_OK=正常处理 ERR_CLSD=连接关闭
 */
static err_t tcp_recv_cb(void *arg, struct tcp_pcb *tpcb, struct pbuf *p, err_t err)
{
    if(err != ERR_OK || p == NULL)
    {
        tcp_pending_close = 1;
        g_tcp_connected = 0;
        if(err != ERR_OK)
        {
            // 异常路径：lwIP 将自行释放该 pcb，必须立即清空全局指针避免 UAF
            tcp_pcb = NULL;
        }
        /* 对端优雅 FIN（p==NULL 且 err==ERR_OK）：lwIP 不会自动释放 pcb，
         * 必须由应用 tcp_close。此处故意不清空 tcp_pcb，留给主循环
         * safe_tcp_close() 按全局指针真正关闭释放，避免留下 CLOSE_WAIT
         * 孤儿连接（即之前“PC 看到两条连接 / 设备打印两条 / 心跳只一条 /
         * 重连只断一条”的根因）。 */
        return ERR_CLSD;
    }

    memset(tcp_rx_buf, 0, RX_BUF_SIZE);
    // p 可能是多段 pbuf 链，必须按 tot_len 处理，否则尾部段被丢弃且接收窗口少报
    uint16_t recv_len = (p->tot_len < (RX_BUF_SIZE - 1)) ? p->tot_len : (RX_BUF_SIZE - 1);
    pbuf_copy_partial(p, tcp_rx_buf, recv_len, 0);

    tcp_parse_cmd(tpcb, tcp_rx_buf);
    // 通知lwIP接收缓冲区已处理，释放pbuf内存（按整条链长度通告，避免窗口枯竭）
    tcp_recved(tpcb, p->tot_len);
    pbuf_free(p);

    return ERR_OK;
}


// TCP 发送字符串
// static void tcp_send_str(struct tcp_pcb *tpcb, const char *str)
// {
//     // 快速参数校验
//     if(tpcb == NULL || str == NULL || strlen(str) == 0)
//         return;

//     if(tcp_send_mutex == NULL) {
//         LOG_NET("ERROR: tcp_send_mutex is null, skip send\r\n");
//         return;
//     }

//     // 加锁，串行化发送并保护全局 tcp_pcb
//     osMutexAcquire(tcp_send_mutex, osWaitForever);

//     // 在锁内验证连接有效性
//     if(tcp_pcb == NULL || g_tcp_connected != 1 || tcp_pcb != tpcb) {
//         osMutexRelease(tcp_send_mutex);
//         return;
//     }

//     size_t json_len = strlen(str);
//     u16_t send_len = (u16_t)(json_len + 1);
//     u16_t free_buf = tcp_sndbuf(tcp_pcb);

//     if(free_buf < send_len) {
//         LOG_NET("tcp send buf full, drop pkt\r\n");
//         osMutexRelease(tcp_send_mutex);
//         return;
//     }

//     char send_buf[2048];
//     if(json_len + 1 > sizeof(send_buf)) {
//         LOG_NET("tcp_send_str: json too long (%u), drop\r\n", (unsigned)json_len);
//         osMutexRelease(tcp_send_mutex);
//         return;
//     }

//     memcpy(send_buf, str, json_len);
//     send_buf[json_len] = '\n';

//     err_t ret = tcp_write(tcp_pcb, send_buf, json_len + 1, TCP_WRITE_FLAG_COPY);
//     if(ret != ERR_OK) {
//         LOG_NET("tcp_write fail, err:%d, mark async close\r\n", ret);
//         tcp_pending_close = 1;           // 仅标记，不直接关闭
//         osMutexRelease(tcp_send_mutex);
//         return;
//     }

//     tcp_output(tcp_pcb);
//     osMutexRelease(tcp_send_mutex);
// }


/**
 * @brief 填充心跳数据（运行/注油状态、当前注油口、绑定任务）
 * @param hb_param 心跳结构体指针
 */
void FillHeartBeatData(HeartBeatParam_t *hb_param)
{
    if(hb_param == NULL)
    {
        return;
    }
    memset(hb_param, 0, sizeof(HeartBeatParam_t));

    // 整机运行状态
    hb_param->run_status = main_sys_status.is_Busy;

    // 设备运行时间(秒)：TIM7 1ms 时基换算，开机为0点，约49.7天回绕一次
    hb_param->uptime_sec = HAL_GetTick() / 1000U;

    // 设备基础状态
    hb_param->dev_status.is_oiling = main_sys_status.is_Busy;
    if(main_sys_status.running_mode==SYS_MODE_STARTING)//如果是启动阶段，状态上报也显示为启动中但未注油
    {
        hb_param->run_status = 1;//启动中
        hb_param->dev_status.is_oiling = 0;//未注油
    }
    //当前运行的注油口ID0=无任务运行
    hb_param->dev_status.current_inj_id = g_current_running_inj_id;
     // 匹配判断：TCP绑定出油口 == 当前运行出油口，才使用TCP任务ID
    if(g_tcp_task_bind.bind_inj_id != 0 && g_current_running_inj_id != 0 && g_tcp_task_bind.bind_inj_id == g_current_running_inj_id)
    {
        strncpy(hb_param->dev_status.current_task_id, g_tcp_task_bind.task_id, sizeof(hb_param->dev_status.current_task_id) - 1);
    }
    else
    {
        // 不匹配/无运行任务/无TCP任务，填充本地任务标识
        strncpy(hb_param->dev_status.current_task_id, "0", sizeof(hb_param->dev_status.current_task_id) - 1);
    }
    hb_param->dev_status.current_task_id[sizeof(hb_param->dev_status.current_task_id) - 1] = '\0';
    hb_param->dev_status.current_task_start = 0;
    hb_param->dev_status.estimated_complete = 0;
}


/**
 * @brief 组包签名 heartbeat 并投递 tcp_send_queue
 * @param p_param 已填充的心跳数据
 */
static void tcp_send_heartbeat(HeartBeatParam_t *p_param)
{
    HMAC_SHA256_CTX hmac;
    if(p_param == NULL || tcp_pcb == NULL || g_tcp_connected !=1)
    {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    uint64_t ts = Get_Unix_Second();

    // 签名用临时对象
    cJSON *temp_root = cJSON_CreateObject();//cJSON 构造一个与最终报文结构完全相同的临时对象（不含 sign）
    cJSON_AddStringToObject(temp_root, "device_id", g_device_id);
    
    //device_status子节点
    cJSON *dev_st = cJSON_CreateObject();
    cJSON_AddNumberToObject(dev_st, "current_inj_id", p_param->dev_status.current_inj_id);
    cJSON_AddStringToObject(dev_st, "current_task_id", p_param->dev_status.current_task_id);
    cJSON_AddNumberToObject(dev_st, "current_task_start", p_param->dev_status.current_task_start);
     cJSON_AddBoolToObject(dev_st, "is_oiling", p_param->dev_status.is_oiling ? cJSON_True : cJSON_False);
    cJSON_AddItemToObject(temp_root, "device_status", dev_st);
    
    cJSON_AddNumberToObject(temp_root, "run_status", p_param->run_status);
    cJSON_AddNumberToObject(temp_root, "seq", g_tcp_seq);
    cJSON_AddNumberToObject(temp_root, "ts", ts);
    cJSON_AddStringToObject(temp_root, "type", "heartbeat");
    // uptime 键名字典序排在 type 之后（t<u），签名原文必须保持该插入顺序
    cJSON_AddNumberToObject(temp_root, "uptime", p_param->uptime_sec);

    // 生成无sign的JSON字符串
    char *json_without_sign = cJSON_PrintUnformatted(temp_root);
    if (!json_without_sign) {
        cJSON_Delete(temp_root);
        cJSON_Delete(root);
        return; 
    }
    //LOG_NET("TCP Sorted heartbeat JSON:\r\n%s\r\n", json_without_sign);
    uint8_t hash[32];
    hmac_sha256_init(&hmac, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac, (const uint8_t *)json_without_sign, strlen(json_without_sign));
    hmac_sha256_final(&hmac, hash);
    
    char sign_str[9];
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X", 
            hash[0], hash[1], hash[2], hash[3]);
            
    // 最终发送报文：和签名对象顺序完全一致，最后追加 sign
    cJSON_AddStringToObject(root, "type", "heartbeat");
    cJSON_AddStringToObject(root, "device_id", g_device_id);
    
    cJSON *dev_st_send = cJSON_CreateObject();
    cJSON_AddNumberToObject(dev_st_send, "current_inj_id", p_param->dev_status.current_inj_id);
    cJSON_AddStringToObject(dev_st_send, "current_task_id", p_param->dev_status.current_task_id);
    cJSON_AddNumberToObject(dev_st_send, "current_task_start", p_param->dev_status.current_task_start);
    cJSON_AddBoolToObject(dev_st_send, "is_oiling", p_param->dev_status.is_oiling ? cJSON_True : cJSON_False);
    cJSON_AddItemToObject(root, "device_status", dev_st_send);
    
    cJSON_AddNumberToObject(root, "run_status", p_param->run_status);
    cJSON_AddNumberToObject(root, "seq", g_tcp_seq);
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddNumberToObject(root, "uptime", p_param->uptime_sec);
    cJSON_AddStringToObject(root, "sign", sign_str);
    char *str = cJSON_PrintUnformatted(root);
    if(str)
    {
        // 使用队列投递，不再直接调用 tcp_send_str
        tcp_send_msg_t msg;
        msg.data = (char *)pvPortMalloc(strlen(str) + 1);
        if(msg.data) {
            strcpy(msg.data, str);
            if(xQueueSend(tcp_send_queue, &msg, 0) != pdPASS) {
                vPortFree(msg.data);          // 队列满，丢弃
                LOG_NET("TCP send queue full, drop heartbeat");
            }
        }
        cJSON_PortFree(str);
        g_tcp_seq++;
    }

    cJSON_PortFree(json_without_sign);
    cJSON_Delete(temp_root);//自动递归释放 cap、inj_arr、内部所有子对象
    cJSON_Delete(root);//自动递归释放 cap、inj_arr、内部所有子对象
}


/**
 * @brief 填充状态应答 state_response 专用数据
 * @param resp_param 状态应答结构体指针
 * @param port_idx 注油器下标(0 ~ INJECTOR_CNT-1)
 */
// void FillStateRespData(StateRespParam_t *resp_param, uint16_t port_idx)
// {
//     if(resp_param == NULL || port_idx >= INJECTOR_CNT)
//     {
//         return;
//     }
//     memset(resp_param, 0, sizeof(StateRespParam_t));

//     // 整机运行状态
//     resp_param->run_status = main_sys_status.is_Busy;

//     // 设备基础状态
//     resp_param->dev_status.is_oiling = main_sys_status.is_Busy;
//     if(main_sys_status.running_mode==SYS_MODE_STARTING)//如果是启动阶段，状态上报也显示为启动中但未注油
//     {
//         resp_param->run_status = 1;//启动中
//         resp_param->dev_status.is_oiling = 0;//未注油
//     }
//     resp_param->dev_status.current_inj_id = g_current_running_inj_id;

//     // 匹配判断：TCP绑定出油口 == 当前整机运行出油口，才使用TCP任务ID
//     if(g_tcp_task_bind.bind_inj_id != 0 && g_current_running_inj_id != 0 && g_tcp_task_bind.bind_inj_id == g_current_running_inj_id)
//     {
//         strncpy(resp_param->dev_status.current_task_id, g_tcp_task_bind.task_id, sizeof(resp_param->dev_status.current_task_id) - 1);
//     }
//     else
//     {
//         // 不匹配/无TCP任务固定填"0"
//         strncpy(resp_param->dev_status.current_task_id, "0", sizeof(resp_param->dev_status.current_task_id) - 1);
//     }
//     // 强制末尾补结束符兜底，防止无'\0'乱码
//     resp_param->dev_status.current_task_id[sizeof(resp_param->dev_status.current_task_id) - 1] = '\0';
    
//     resp_param->dev_status.current_task_start = 0;
//     resp_param->dev_status.estimated_complete = 0;

//     // 填充指定单个注油器参数
//     _INJECTOR_INFO *p_inj = &main_sys_status.injector[port_idx];
//     InjectorItem_t *p_item = &resp_param->injector;

//     p_item->inj_id = p_inj->injector_id;

//     if(p_inj->injectRequest == 98)
//     {
//         p_item->status = 2;
//         p_item->last_error_code = 98;
//         strcpy(p_item->last_error_msg, "inject run fail");
//     }
//     else if(p_inj->injectRequest == 66 || p_inj->injectRequest == 99)
//     {
//         p_item->status = 0;
//         p_item->last_error_code = 0;
//         strcpy(p_item->last_error_msg, "");
//     }
//     else
//     {
//         p_item->status = 1;
//         p_item->last_error_code = 0;
//         strcpy(p_item->last_error_msg, "");
//     }

//     // 单位转换：秒 → 毫秒
//     p_item->inj_ts = (uint32_t)p_inj->interval * 1000U;
//     p_item->inj_vs = p_inj->volume;
// }


/**
 * @brief 填充单个注油口状态（ID、故障、周期、油量等）
 * @param p_item 单个注油口状态输出结构体
 * @param port_idx 注油口数组下标 0~7
 */
static void FillSingleInjectorItem(InjectorItem_t *p_item, uint16_t port_idx)
{
    if(p_item == NULL || port_idx >= INJECTOR_CNT)
        return;
    // port_idx 0~7 对应 main_sys_status.injector[0] ~ [7]
    _INJECTOR_INFO *p_inj = &main_sys_status.injector[port_idx];
    _INJECTOR_ERR_INFO *p_err = &injector_err_list[port_idx];
    // 上报给上位机的inj_id还原为1~8
    p_item->inj_id = p_inj->injector_id;

    if(p_err->err_code > 0)//判断是否有故障代码
    {
        p_item->status = 2;
    }
    else
    {
        p_item->status = 0;
    }
    p_item->inj_ts = (uint32_t)p_inj->interval;
    p_item->inj_vs = p_inj->volume;

    // 填充全局故障数组的错误码、描述
    p_item->last_error_code = p_err->err_code;
    strncpy(p_item->last_error_msg, p_err->err_msg, sizeof(p_item->last_error_msg)-1);
    p_item->last_error_msg[sizeof(p_item->last_error_msg)-1] = '\0';
    
    p_item->progress_ts = (uint32_t)p_inj->executionTime;//转发定时器剩余倒计时到上报结构体 progress_ts
    p_item->inj_acvs = p_inj->current_progress;  // 修改：读取实时注油进度
}


/**
 * @brief 填充整机公共状态（运行状态、当前注油口、任务 ID）
 * @param resp_param 输出结构体
 */
static void FillCommonDeviceStatus(StateRespParam_t *resp_param)
{
    memset(resp_param, 0, sizeof(StateRespParam_t));
    // 整机运行状态
    resp_param->run_status = main_sys_status.is_Busy;
    // 运行模式：0=STARTING/1=READY/2=AUTO/3=MONITOR/4=SETTING，直接取 main_sys_status
    resp_param->running_mode = (uint8_t)main_sys_status.running_mode;
    resp_param->dev_status.is_oiling = main_sys_status.is_Busy;

    if(main_sys_status.running_mode==SYS_MODE_STARTING)
    {
        resp_param->run_status = 1;
        resp_param->dev_status.is_oiling = 0;
    }
    resp_param->dev_status.current_inj_id = g_current_running_inj_id;

    // task_id匹配逻辑不变
    if(g_tcp_task_bind.bind_inj_id != 0 && g_current_running_inj_id != 0 && g_tcp_task_bind.bind_inj_id == g_current_running_inj_id)
    {
        strncpy(resp_param->dev_status.current_task_id, g_tcp_task_bind.task_id, sizeof(resp_param->dev_status.current_task_id) - 1);
    }
    else
    {
        strncpy(resp_param->dev_status.current_task_id, "0", sizeof(resp_param->dev_status.current_task_id) - 1);
    }
    resp_param->dev_status.current_task_id[sizeof(resp_param->dev_status.current_task_id) - 1] = '\0';
    resp_param->dev_status.current_task_start = 0;
    resp_param->dev_status.estimated_complete = 0;
}


/**
 * @brief 组合公共状态 + 单口状态，供指定端口状态应答
 * @param resp_param 应答结构体
 * @param port_idx 端口下标
 */
void FillStateRespData(StateRespParam_t *resp_param, uint16_t port_idx)
{
    // port_idx 已经是转换后的数组下标 0~7
    if(resp_param == NULL || port_idx >= INJECTOR_CNT)
        return;
    FillCommonDeviceStatus(resp_param);
    FillSingleInjectorItem(&resp_param->injector, port_idx);
}


/**
 * @brief 发送单端口 state_response 状态应答
 * @param p_param 待上报的状态应答数据
 */
void tcp_send_state_response(StateRespParam_t *p_param)
{
    HMAC_SHA256_CTX hmac;
    if(p_param == NULL || tcp_pcb == NULL || g_tcp_connected !=1)
    {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    cJSON *inj_arr = cJSON_CreateArray();
    uint64_t ts = Get_Unix_Second();

    cJSON *item = cJSON_CreateObject();
    cJSON_AddNumberToObject(item, "inj_acvs",        p_param->injector.inj_acvs);
    cJSON_AddNumberToObject(item, "inj_id",          p_param->injector.inj_id);
    cJSON_AddNumberToObject(item, "inj_ts",          p_param->injector.inj_ts);
    cJSON_AddNumberToObject(item, "inj_vs",          p_param->injector.inj_vs);
    cJSON_AddNumberToObject(item, "last_error_code", p_param->injector.last_error_code);
    cJSON_AddStringToObject(item, "last_error_msg",  p_param->injector.last_error_msg);
    cJSON_AddNumberToObject(item, "progress_ts",     p_param->injector.progress_ts);
    cJSON_AddNumberToObject(item, "status",          p_param->injector.status);
    cJSON_AddItemToArray(inj_arr, item);

    // 签名临时对象，字段顺序同heartbeat，仅type="state_response"
    cJSON *temp_root = cJSON_CreateObject();
    cJSON *inj_copy = cJSON_Duplicate(inj_arr, 1);

    cJSON_AddStringToObject(temp_root, "device_id", g_device_id);
    // device_status 子对象：字典序
    cJSON *dev_st = cJSON_CreateObject();
    cJSON_AddNumberToObject(dev_st, "current_inj_id",    p_param->dev_status.current_inj_id);
    cJSON_AddStringToObject(dev_st, "current_task_id",  p_param->dev_status.current_task_id);
    cJSON_AddNumberToObject(dev_st, "current_task_start",p_param->dev_status.current_task_start);
    cJSON_AddNumberToObject(dev_st, "estimated_complete",p_param->dev_status.estimated_complete);
    cJSON_AddBoolToObject(dev_st, "is_oiling", p_param->dev_status.is_oiling ? cJSON_True : cJSON_False);
    cJSON_AddItemToObject(temp_root, "device_status", dev_st);

    cJSON_AddItemToObject(temp_root, "injectors", inj_copy);
    cJSON_AddNumberToObject(temp_root, "run_status", p_param->run_status);
    cJSON_AddNumberToObject(temp_root, "running_mode", p_param->running_mode);
    cJSON_AddNumberToObject(temp_root, "seq", g_tcp_seq);
    cJSON_AddNumberToObject(temp_root, "ts", ts);
    cJSON_AddStringToObject(temp_root, "type", "state_response"); //只改此处type

    char *json_without_sign = cJSON_PrintUnformatted(temp_root);
    if (!json_without_sign) {
        cJSON_Delete(temp_root);
        cJSON_Delete(inj_arr);
        cJSON_Delete(root);
        return;
    }
    //LOG_NET("TCP Sorted state_response JSON:\r\n%s\r\n", json_without_sign);

    // HMAC签名
    uint8_t hash[32];
    hmac_sha256_init(&hmac, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac, (const uint8_t *)json_without_sign, strlen(json_without_sign));
    hmac_sha256_final(&hmac, hash);

    char sign_str[9];
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X",
            hash[0], hash[1], hash[2], hash[3]);

    // 最终报文组装
    cJSON_AddStringToObject(root, "type", "state_response"); //应答报文type
    cJSON_AddStringToObject(root, "device_id", g_device_id);

    cJSON *dev_st_send = cJSON_CreateObject();
    cJSON_AddNumberToObject(dev_st_send, "current_inj_id", p_param->dev_status.current_inj_id);
    cJSON_AddStringToObject(dev_st_send, "current_task_id", p_param->dev_status.current_task_id);
    cJSON_AddNumberToObject(dev_st_send, "current_task_start", p_param->dev_status.current_task_start);
    cJSON_AddNumberToObject(dev_st_send, "estimated_complete", p_param->dev_status.estimated_complete);
    cJSON_AddBoolToObject(dev_st_send, "is_oiling", p_param->dev_status.is_oiling ? cJSON_True : cJSON_False);
    cJSON_AddItemToObject(root, "device_status", dev_st_send);

    cJSON_AddItemToObject(root, "injectors", inj_arr);
    cJSON_AddNumberToObject(root, "run_status", p_param->run_status);
    cJSON_AddNumberToObject(root, "running_mode", p_param->running_mode);
    cJSON_AddNumberToObject(root, "seq", g_tcp_seq);
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddStringToObject(root, "sign", sign_str);
    
    char *str = cJSON_PrintUnformatted(root);
    if(str)
    {
        // 使用队列投递，不再直接调用 tcp_send_str
        tcp_send_msg_t msg;
        msg.data = (char *)pvPortMalloc(strlen(str) + 1);
        if(msg.data) {
            strcpy(msg.data, str);
            if(xQueueSend(tcp_send_queue, &msg, 0) != pdPASS) {
                vPortFree(msg.data);          // 队列满，丢弃
                LOG_NET("TCP send queue full, drop state_response");
            }
        }
        cJSON_PortFree(str);
        g_tcp_seq++;
    }

    cJSON_PortFree(json_without_sign);
    cJSON_Delete(temp_root);
    cJSON_Delete(root);
}


/**
 * @brief 一次上报全部 8 个注油口状态（req_inj_id=0）
 */
void tcp_send_all_state_response(void)
{
    if(tcp_pcb == NULL || g_tcp_connected !=1)
        return;

    cJSON *root = cJSON_CreateObject();
    cJSON *inj_arr = cJSON_CreateArray();
    uint64_t ts = Get_Unix_Second();

    StateRespParam_t temp_param;
    FillCommonDeviceStatus(&temp_param);
    // 循环填充全部出油口，内部字段严格字典序
    for(uint16_t i = 0; i < INJECTOR_CNT; i++)
    {
        InjectorItem_t item = {0};
        FillSingleInjectorItem(&item, i);
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "inj_acvs",        item.inj_acvs);
        cJSON_AddNumberToObject(obj, "inj_id",          item.inj_id);
        cJSON_AddNumberToObject(obj, "inj_ts",          item.inj_ts);
        cJSON_AddNumberToObject(obj, "inj_vs",          item.inj_vs);
        cJSON_AddNumberToObject(obj, "last_error_code", item.last_error_code);
        cJSON_AddStringToObject(obj, "last_error_msg",  item.last_error_msg);
        cJSON_AddNumberToObject(obj, "progress_ts",     item.progress_ts);
        cJSON_AddNumberToObject(obj, "status",          item.status);
        cJSON_AddItemToArray(inj_arr, obj);
    }

    // device_status子对象，内部字段字典序
    cJSON *dev_st = cJSON_CreateObject();
    cJSON_AddNumberToObject(dev_st, "current_inj_id",    temp_param.dev_status.current_inj_id);
    cJSON_AddStringToObject(dev_st, "current_task_id",  temp_param.dev_status.current_task_id);
    cJSON_AddNumberToObject(dev_st, "current_task_start",temp_param.dev_status.current_task_start);
    cJSON_AddNumberToObject(dev_st, "estimated_complete",temp_param.dev_status.estimated_complete);
    cJSON_AddBoolToObject(dev_st, "is_oiling", temp_param.dev_status.is_oiling ? cJSON_True : cJSON_False);

    // 顶层字典序（不含sign）
    cJSON_AddStringToObject(root, "device_id", g_device_id);
    cJSON_AddItemToObject(root, "device_status", dev_st);
    cJSON_AddItemToObject(root, "injectors", inj_arr);
    cJSON_AddNumberToObject(root, "run_status", temp_param.run_status);
    cJSON_AddNumberToObject(root, "running_mode", temp_param.running_mode);
    cJSON_AddNumberToObject(root, "seq", g_tcp_seq);
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddStringToObject(root, "type", "state_response");

    // 生成无签名字符串用于HMAC计算
    char *json_without_sign = cJSON_PrintUnformatted(root);
    if (!json_without_sign) {
        cJSON_Delete(root);
        return;
    }
    // HMAC签名计算
    uint8_t hash[32];
    HMAC_SHA256_CTX hmac;
    hmac_sha256_init(&hmac, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac, (const uint8_t *)json_without_sign, strlen(json_without_sign));
    hmac_sha256_final(&hmac, hash);
    char sign_str[9];
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X", hash[0], hash[1], hash[2], hash[3]);

    // 仅最后追加sign字段
    cJSON_AddStringToObject(root, "sign", sign_str);
    
    char *str = cJSON_PrintUnformatted(root);
    if(str)
    {
        // 使用队列投递，不再直接调用 tcp_send_str
        tcp_send_msg_t msg;
        msg.data = (char *)pvPortMalloc(strlen(str) + 1);
        if(msg.data) {
            strcpy(msg.data, str);
            if(xQueueSend(tcp_send_queue, &msg, 0) != pdPASS) {
                vPortFree(msg.data);          // 队列满，丢弃
                LOG_NET("TCP send queue full, drop all state_response");
            }
        }
        cJSON_PortFree(str);
        g_tcp_seq++;
    }

    cJSON_PortFree(json_without_sign);
    cJSON_Delete(root);
}


//======================== 阀体供油策略：去重 / 分次调度 helper =============================
// 注油准入判据（统一判据，三处共用）：
//   返回 1 = 允许注油（系统处于 SYS_MODE_READY 就绪模式 且 当前不忙）；
//   返回 0 = 不允许注油。
// 三处共用本判据，但【后续动作各自不同】，语义不合并：
//   ① type1/2/4（TCP_task_processing_task）：不允许 -> 丢弃该任务并 tcp_report_fail（网关可重试）。
//   ② type=3 已排程批次（task_scheduler_task）：不允许 -> 【保留表项】等条件恢复后按原 exec_at 补执行；
//      到点后超过 SPLIT_EXEC_TIMEOUT_SEC(10s) 仍触发不了 -> 【超时丢弃】上报错误码12并回收槽位
//      （不按当下状态细分原因，瞬时值不能代表 10s 内未执行的原因；状态由 error_msg 带出）。
//      exec_at==0 的立即任务入表时已赋当前 Unix 秒为基准，与定时批次统一走上述超时逻辑，
//      不再有"条件不满足当场丢弃"分支。
//   ③ 离线自主整轮注油（task_scheduler_task）：不允许 -> 本拍跳过且不推进 last_fire_unix（下拍重试）。
// 说明：SYS_MODE_READY 由电机初始化成功后的 set_mode_if_starting(SYS_MODE_READY) 置位，
//   即设备上电完成自检进入就绪态；其余模式（STARTING/MONITOR/SETTING/AUTO）一律不放行注油。
/**
 * @brief 判断系统就绪且空闲（SYS_MODE_READY && !is_Busy）
 * @retval 1=系统就绪且空闲可注油 0=不允许
 */
static inline uint8_t inject_task_allowed(void)
{
    return (uint8_t)((main_sys_status.running_mode == SYS_MODE_READY) && (main_sys_status.is_Busy == 0));
}


// 去重：同一子任务（task_id + sub_index）是否已处理过（防止重传帧重复注油，契约 §4.2-6 / §6.2）
/**
 * @brief 查询 (task_id, sub_index) 复合键是否已受理（防重传）
 * @param task_id 任务 ID
 * @param sub_index 批次序号（非分次任务为 0）
 * @retval 1=已受理过（重复帧） 0=新任务
 */
static uint8_t dedup_is_duplicate(const char *task_id, uint16_t sub_index)
{
    for(uint8_t i = 0; i < DEDUP_RING_MAX; i++)
    {
        if(g_dedup_ring[i].task_id[0] == '\0') continue; // 空槽
        if(g_dedup_ring[i].sub_index != sub_index) continue;
        if(strncmp(g_dedup_ring[i].task_id, task_id, TASK_ID_LEN - 1) == 0)
            return 1;
    }
    return 0;
}


/**
 * @brief 受理成功后把 (task_id, sub_index) 写入去重环
 * @param task_id 任务 ID
 * @param sub_index 批次序号（非分次任务为 0）
 */
static void dedup_mark(const char *task_id, uint16_t sub_index)
{
    memset(&g_dedup_ring[g_dedup_wpos], 0, sizeof(DedupKey_t));
    strncpy(g_dedup_ring[g_dedup_wpos].task_id, task_id, TASK_ID_LEN - 1);
    g_dedup_ring[g_dedup_wpos].task_id[TASK_ID_LEN - 1] = '\0';
    g_dedup_ring[g_dedup_wpos].sub_index = sub_index;
    g_dedup_wpos = (g_dedup_wpos + 1) % DEDUP_RING_MAX;
}


/**
 * @brief type=3 批次按 exec_at 加入调度表，表满返回 -1
 * @param p 分次任务解析结果
 * @retval 0=入表成功 -1=调度表已满
 */
static int8_t sched_add_split_task(const TaskOrderInfo_t *p)
{
    for(uint8_t i = 0; i < SCHED_MAX; i++)
    {
        if(g_sched_list[i].valid == 0)
        {
            SplitTaskSched_t *s = &g_sched_list[i];
            memset(s, 0, sizeof(SplitTaskSched_t));
            s->valid     = 1;
            s->done      = 0;
            s->inj_id    = p->inj_id;
            s->inj_v     = p->inj_v;
            // exec_at==0 的立即任务：入表时用当前 Unix 秒作为时间基准，使其与定时批次统一走
            //   "到点执行 + 超 SPLIT_EXEC_TIMEOUT_SEC(10s) 丢弃"逻辑。仅在调度表副本赋时，
            //   p->exec_at 原值不变（离线轮次捕获等处仍按原始 exec_at 判定）。
            s->exec_at   = (p->exec_at > 0U) ? p->exec_at : (uint32_t)Get_Unix_Second();
            s->sub_index = p->sub_index;
            s->sub_total = p->sub_total;
            strncpy(s->task_id, p->task_id, TASK_ID_LEN - 1);
            s->task_id[TASK_ID_LEN - 1] = '\0';
            return 0;
        }
    }
    return -1;
}


// 解析网关下发指令
// ===================== 协议签名：JSON 键字典序规范化 =====================
// 依据：协议 V2.7 §2.4.1「提取消息中所有字段（排除sign字段）→ 按key字母顺序排序 →
//       构建JSON字符串 → HMAC-SHA256」。
// 契约：
//   ① 排序【对象】的键（key 字节序，strcmp，区分大小写 —— 与网关侧 Go 的
//      sort.Strings / json.Marshal(map) 行为一致）；
//   ② 【不】重排数组元素顺序（数组元素的先后是有语义的，不能排序）；
//   ③ 递归处理嵌套对象。
// 目的：让设备算出的签名原文与网关算出的完全一致，不依赖「报文里键的原始顺序」，
//       避免网关调整字段顺序后设备验签失败。
//
// 注：cJSON 官方版本未提供排序接口，此处自行实现。
//     cJSON 的对象子节点是 child/next/prev 双向链表，重排后必须同步维护 prev。
/**
 * @brief 验签排序用的对象键比较（strcmp 字节序）
 * @param a 待比较的对象键 A
 * @param b 待比较的对象键 B
 * @retval strcmp 字节序语义：<0 / 0 / >0
 */
static int json_key_cmp(const char *a, const char *b)
{
    if(a == NULL && b == NULL) return 0;
    if(a == NULL) return -1;
    if(b == NULL) return 1;
    return strcmp(a, b);
}


// 对单个对象的直接子节点按键做稳定排序（就地重排 child 链表）
// 算法：稳定 selection sort —— 维护两条【独立】链表：
//   rest = 尚未排序的部分（原链），out = 已排好序的部分（结果链）。
//   每轮从 rest 中找出最小节点、摘下后挂到 out 尾部。
// 为何不用「定长数组收集 + 重建」：数组必须有上限，键数超限时尾部节点会被孤立
//   —— 既丢字段（签名串少字段 -> 验签必失败），又因 cJSON_Delete 只沿 next 遍历
//   而永久泄漏（cJSON 走 pvPortMalloc，泄漏会耗尽堆）。
// 为何不用「就地摘链插入」：插入位置搜索会扫回刚插入的节点自身 -> 成环死循环。
// 本算法的两条链各自独立遍历，结构上不可能自环；且零额外缓冲区 -> 无键数上限。
/**
 * @brief 稳定选择排序：重排单个 cJSON 对象的子键
 * @param obj 待按键排序的 cJSON 对象
 */
static void json_sort_object_children(cJSON *obj)
{
    if(obj == NULL || obj->child == NULL) return;

    cJSON *rest     = obj->child;   // 未排序部分
    cJSON *out_head = NULL;         // 已排序部分（头）
    cJSON *out_tail = NULL;         // 已排序部分（尾）

    while(rest != NULL)
    {
        // 在 rest 中找最小节点（相同 key 取最先出现者 -> 稳定）
        cJSON *best      = rest;
        cJSON *best_prev = NULL;
        cJSON *prev      = rest;
        for(cJSON *c = rest->next; c != NULL; prev = c, c = c->next)
        {
            if(json_key_cmp(c->string, best->string) < 0)
            {
                best      = c;
                best_prev = prev;
            }
        }

        // 把 best 从 rest 摘下
        if(best_prev != NULL)
        {
            best_prev->next = best->next;
        }
        else
        {
            rest = best->next;
        }
        if(best->next != NULL)
        {
            best->next->prev = best_prev;
        }
        best->next  = NULL;
        best->prev  = NULL;

        // 挂到 out 尾部
        if(out_tail != NULL)
        {
            out_tail->next = best;
            best->prev     = out_tail;
        }
        else
        {
            out_head      = best;
            best->prev    = NULL;
        }
        out_tail = best;
    }

    obj->child = out_head;
}


/**
 * @brief 递归规范化 JSON：对象按键排序、数组元素保序
 * @param node 待递归规范化的 cJSON 节点
 */
static void json_sort_keys(cJSON *node)
{
    if(node == NULL) return;

    int type = node->type & 0xFF;   // 屏蔽 cJSON_IsReference / cJSON_StringIsConst 标志位

    if(type == cJSON_Object)
    {
        // 先递归子节点，再排本层（子节点排序不依赖本层顺序）
        for(cJSON *c = node->child; c != NULL; c = c->next)
        {
            json_sort_keys(c);
        }
        json_sort_object_children(node);
    }
    else if(type == cJSON_Array)
    {
        // 数组：元素顺序不动，仅递归元素内部的对象
        for(cJSON *c = node->child; c != NULL; c = c->next)
        {
            json_sort_keys(c);
        }
    }
}


/**
 * @brief TCP 入站统一验签并分发下行指令（任务/状态/停止/重启/升级）
 * @param tpcb 当前 TCP PCB
 * @param buf 收到的 JSON 报文字符串
 */
static void tcp_parse_cmd(struct tcp_pcb *tpcb, char *buf)
{
    char *sign_src = NULL;    // 统一指向签名字符串
    cJSON *temp_sign = NULL;
    uint16_t req_inj_id = 0;  // 存储状态请求下发的端口ID
    int offline_sim_req = 0;  // 【通讯测试模式已停用】net_test_ctrl 报文仍验签，但该值不再生效
    HMAC_SHA256_CTX hmac;
    RebootCmd_t reboot_cmd = {0};
    /* upgrade 解析临时变量 */
    uint32_t ota_new_len = 0U;
    uint32_t ota_new_crc32 = 0U;
    char    *ota_filename = NULL;

    LOG_NET("TCP Recv JSON:\r\n%s\r\n", buf);
    cJSON *root = cJSON_Parse(buf);
    if(!root) return;

    cJSON *type    = cJSON_GetObjectItem(root, "type");
    cJSON *device_id = cJSON_GetObjectItem(root, "device_id");
    cJSON *seq     = cJSON_GetObjectItem(root, "seq");
    cJSON *ts      = cJSON_GetObjectItem(root, "ts");
    cJSON *sign    = cJSON_GetObjectItem(root, "sign");

    if(!type || type->type != cJSON_String)            goto exit;
    if(!device_id || device_id->type != cJSON_String)  goto exit;
    if(!seq || seq->type != cJSON_Number)              goto exit;
    if(!ts || ts->type != cJSON_Number)                goto exit;
    if(!sign || sign->type != cJSON_String)            goto exit;

    if(strcmp(device_id->valuestring, g_device_id) != 0) 
    {
        LOG_NET("Device ID verification failed!\r\n");
        goto exit;
    }

    uint32_t curr_seq = (uint32_t)seq->valuedouble;
    uint64_t curr_ts  = (uint64_t)ts->valuedouble;

    uint64_t now_ts = Get_Unix_Second();
    int64_t time_diff = llabs((int64_t)now_ts - (int64_t)curr_ts);
    if(time_diff > TIME_VALID_SEC)  
    {
        LOG_NET("Time verification failed!\r\n");
        // goto exit;
    }

    if(curr_seq == g_last_cmd_seq)
    {
        LOG_NET("Sequence number verification failed!\r\n");
        // goto exit;
    }
    g_last_cmd_seq = curr_seq;

    char ts_cmd_str[21] = {0};
    uint64_to_str(curr_ts, ts_cmd_str);

    memset(g_task_order_buf, 0, sizeof(g_task_order_buf));
    g_task_order_cnt = 0;
    memset(tcp_sign_buf_2048, 0, sizeof(tcp_sign_buf_2048));

    if(strcmp(type->valuestring, "task_order") == 0)//任务指令
    {
        cJSON *task_info_arr = cJSON_GetObjectItem(root, "task_info");
        if(!task_info_arr ||  task_info_arr->type != cJSON_Array) goto exit;

        int arr_size = cJSON_GetArraySize(task_info_arr);

        for(int i = 0; i < arr_size && i < TASK_DATA_MAX; i++)
        {
            cJSON *item = cJSON_GetArrayItem(task_info_arr, i);
            if(!item) continue;

            // 严格按英文字典序获取字段
            cJSON *p_inj_id  = cJSON_GetObjectItem(item, "inj_id");
            cJSON *p_inj_ts  = cJSON_GetObjectItem(item, "inj_ts");
            cJSON *p_inj_v   = cJSON_GetObjectItem(item, "inj_v");
            cJSON *p_task_id = cJSON_GetObjectItem(item, "task_id");
            // 新增：分次任务字段（契约 §2.2，缺省按类型安全取 0/1）
            cJSON *p_task_type = cJSON_GetObjectItem(item, "task_type");
            cJSON *p_exec_at   = cJSON_GetObjectItem(item, "exec_at");
            cJSON *p_sub_index = cJSON_GetObjectItem(item, "sub_index");
            cJSON *p_sub_total = cJSON_GetObjectItem(item, "sub_total");
            cJSON *p_total_x10 = cJSON_GetObjectItem(item, "total_x10");
            cJSON *p_adj_period= cJSON_GetObjectItem(item, "adj_period_sec");

            // 字段必填合法性校验
            if(!p_task_id || !p_inj_id || !p_inj_v || !p_inj_ts)
            {
                continue;
            }

            TaskOrderInfo_t *p_buf = &g_task_order_buf[g_task_order_cnt];
            memset(p_buf,0,sizeof(TaskOrderInfo_t));
            strncpy(p_buf->task_id, p_task_id->valuestring, sizeof(p_buf->task_id) - 1);
            p_buf->inj_id     = (uint16_t)p_inj_id->valuedouble;
            p_buf->inj_ts     = (uint32_t)p_inj_ts->valuedouble;
            p_buf->inj_v      = (uint32_t)p_inj_v->valuedouble;
            p_buf->task_type  = (uint8_t)(p_task_type ? p_task_type->valuedouble : 1);
            p_buf->exec_at    = (uint32_t)(p_exec_at   ? p_exec_at->valuedouble   : 0);
            // sub_index/sub_total 数值钳制：非整数或越界（<1 / >65535）一律归 0（=非法值），
            // 由后续 type=3 契约校验统一拒绝并上报失败；避免 (uint16_t) 强转把越界值截断成"看起来合法"的数。
            {
                double d_sub_index = p_sub_index ? p_sub_index->valuedouble : 0;
                double d_sub_total = p_sub_total ? p_sub_total->valuedouble : 0;
                p_buf->sub_index = (uint16_t)((d_sub_index >= 1 && d_sub_index <= 65535) ? d_sub_index : 0);
                p_buf->sub_total = (uint16_t)((d_sub_total >= 1 && d_sub_total <= 65535) ? d_sub_total : 0);
            }
            p_buf->total_x10  = (uint32_t)(p_total_x10 ? p_total_x10->valuedouble : 0);
            p_buf->adj_period_sec = (uint32_t)(p_adj_period ? p_adj_period->valuedouble : 0);

            g_task_order_cnt++;
        }

        // 注：写入队列/调度表的动作已移至签名校验通过后（见函数末尾 task_order 分支），
        // 防止伪造 task_order 帧在未验签的情况下即触发注油。
        // 新建临时cJSON，按字典序构造签名原文
        temp_sign = cJSON_CreateObject();
        if(!temp_sign) goto exit;
        cJSON *arr_copy  = cJSON_Duplicate(task_info_arr, 1); // 深拷贝数组
        if(!arr_copy) goto exit;
        // 签名原文规范化为字典序（协议 §2.4.1）：使设备算出的签名串与网关算出的完全一致，
        // 不再依赖「报文里键的原始顺序」——网关调整字段顺序或按键排序下发时，设备仍能验签通过。
        // 规则：对象键按字节序排列（strcmp，区分大小写，与网关 Go 的 sort.Strings/json.Marshal 一致）；
        //       数组元素顺序保持不变（元素先后有语义，不能排序），仅递归元素内部的对象。
        json_sort_keys(arr_copy);
        // 字典序：device_id → seq → task_info → ts → type
        cJSON_AddStringToObject(temp_sign, "device_id", g_device_id);
        cJSON_AddNumberToObject(temp_sign, "seq", curr_seq);
        cJSON_AddItemToObject(temp_sign, "task_info", arr_copy);
        cJSON_AddNumberToObject(temp_sign, "ts", curr_ts);
        cJSON_AddStringToObject(temp_sign, "type", "task_order");

        // 导出签名字符串
        sign_src = cJSON_PrintUnformatted(temp_sign);
        if(sign_src)
        {
            //LOG_NET("TCP Sorted task_order JSON:\r\n%s\r\n", sign_src);
        }
    }
    else if(strcmp(type->valuestring, "state_request") == 0)//状态请求
    {
        cJSON *req_inj = cJSON_GetObjectItem(root, "inj_id");
        // 校验 inj_id 字段合法性
        if(!req_inj || req_inj->type != cJSON_Number)
        {
            LOG_NET("state_request inj_id invalid!\r\n");
            goto exit;
        }
        req_inj_id = (uint16_t)req_inj->valuedouble;

        // 字典序：device_id → inj_id → seq → ts → type
        snprintf(tcp_sign_buf_2048, sizeof(tcp_sign_buf_2048),
            "{\"device_id\":\"%s\",\"inj_id\":%u,\"seq\":%lu,\"ts\":%s,\"type\":\"state_request\"}",
            g_device_id,
            req_inj_id,
            (unsigned long)curr_seq,
            ts_cmd_str
        );
        //LOG_NET("TCP Sorted state_request JSON:\r\n%s\r\n", tcp_sign_buf_2048);
        sign_src = tcp_sign_buf_2048;
    }
    else if(strcmp(type->valuestring, "task_empty") == 0)//任务空闲通知
    {
        cJSON *msg = cJSON_GetObjectItem(root, "message");
        cJSON *wait = cJSON_GetObjectItem(root, "wait_time");
        if(!msg || msg->type != cJSON_String || !wait || wait->type != cJSON_Number)
        {
            goto exit;
        }
        // 字典序：device_id < message < seq < ts < type < wait_time
        snprintf(tcp_sign_buf_2048, sizeof(tcp_sign_buf_2048),
            "{\"device_id\":\"%s\",\"message\":\"%s\",\"seq\":%lu,\"ts\":%s,\"type\":\"task_empty\",\"wait_time\":%d}",
            g_device_id,
            msg->valuestring,
            (unsigned long)curr_seq,
            ts_cmd_str,
            (int)wait->valuedouble);

        //LOG_NET("TCP Sorted task_empty JSON:\r\n%s\r\n", tcp_sign_buf_2048);
        sign_src = tcp_sign_buf_2048;
    }
    else if(strcmp(type->valuestring, "stop_task") == 0)//停止任务
    {
        cJSON *task_id = cJSON_GetObjectItem(root, "task_id");
        if(!task_id || task_id->type != cJSON_String)
        {
            goto exit;
        }

        memset(g_stop_target_task_id, 0, sizeof(g_stop_target_task_id));
        strncpy(g_stop_target_task_id, task_id->valuestring, sizeof(g_stop_target_task_id)-1);
        g_stop_target_task_id[sizeof(g_stop_target_task_id)-1] = '\0';

        // 字典序：device_id → seq → task_id → ts → type
        snprintf(tcp_sign_buf_2048, sizeof(tcp_sign_buf_2048),
            "{\"device_id\":\"%s\",\"seq\":%lu,\"task_id\":\"%s\",\"ts\":%s,\"type\":\"stop_task\"}",
            g_device_id,
            (unsigned long)curr_seq,
            task_id->valuestring,
            ts_cmd_str);
        //LOG_NET("TCP Sorted stop_task JSON:\r\n%s\r\n", tcp_sign_buf_2048);
        sign_src = tcp_sign_buf_2048;
    }
    else if(strcmp(type->valuestring, "heartbeat_ack") == 0)//心跳确认
    {
        // 提取新增字段并做合法性校验
        cJSON *server_time = cJSON_GetObjectItem(root, "server_time");
        cJSON *has_task    = cJSON_GetObjectItem(root, "has_pending_task");
        if(!server_time || server_time->type != cJSON_Number || !has_task || (has_task->type != cJSON_True && has_task->type != cJSON_False))
        {
            goto exit;
        }

        // 此处读取服务端时间、待任务标记，存入全局变量
        uint64_t server_ts = (uint64_t)server_time->valuedouble;
        bool pending_task  = (has_task->type == cJSON_True) ? true : false;
        // 分别转换 ts、server_time 为字符串
        char server_ts_str[21] = {0};
        uint64_to_str_2(server_ts, server_ts_str, sizeof(server_ts_str));
        LOG_NET("Server time: %s, Has pending task: %d\r\n", server_ts_str, pending_task);
        
        // 严格按英文字典序拼接签名字符串（剔除 sign 字段）
        // 字段顺序：device_id → has_pending_task → seq → server_time → ts → type
        snprintf(tcp_sign_buf_2048, sizeof(tcp_sign_buf_2048),
            "{\"device_id\":\"%s\",\"has_pending_task\":%s,\"seq\":%lu,\"server_time\":%s,\"ts\":%s,\"type\":\"heartbeat_ack\"}",
            g_device_id,
            has_task->type == cJSON_True ? "true" : "false",
            (unsigned long)curr_seq,
            server_ts_str,
            ts_cmd_str);

        //LOG_NET("TCP Sorted heartbeat_ack JSON:\r\n%s\r\n", tcp_sign_buf_2048);
        sign_src = tcp_sign_buf_2048;
    }
    else if(strcmp(type->valuestring, "device_reboot") == 0)//设备重启
    {
        cJSON *delay_obj = cJSON_GetObjectItem(root, "delay");
        cJSON *reason_obj = cJSON_GetObjectItem(root, "reason");

        // 解析可选字段，缺省用默认值
        if(delay_obj && delay_obj->type == cJSON_Number)
        {
            reboot_cmd.delay_sec = (uint32_t)delay_obj->valuedouble;
        }
        if(reason_obj && reason_obj->type == cJSON_String)
        {
            strncpy(reboot_cmd.reason, reason_obj->valuestring, sizeof(reboot_cmd.reason)-1);
            reboot_cmd.reason[sizeof(reboot_cmd.reason)-1] = '\0';
        }

        // 按字典序构造签名原文：delay → device_id → reason → seq → ts → type
        temp_sign = cJSON_CreateObject();
        if(!temp_sign) goto exit;

        if(delay_obj && delay_obj->type == cJSON_Number)
        {
            cJSON_AddNumberToObject(temp_sign, "delay", reboot_cmd.delay_sec);
        }
        cJSON_AddStringToObject(temp_sign, "device_id", g_device_id);
        if(reason_obj && reason_obj->type == cJSON_String)
        {
            cJSON_AddStringToObject(temp_sign, "reason", reboot_cmd.reason);
        }
        cJSON_AddNumberToObject(temp_sign, "seq", curr_seq);
        cJSON_AddNumberToObject(temp_sign, "ts", curr_ts);
        cJSON_AddStringToObject(temp_sign, "type", "device_reboot");

        sign_src = cJSON_PrintUnformatted(temp_sign);
        if(sign_src == NULL)
        {
            goto exit;
        }
    }
    else if(strcmp(type->valuestring, "upgrade") == 0)//升级指令
    {
        cJSON *obj_crc       = cJSON_GetObjectItem(root, "crc");
        cJSON *obj_filename  = cJSON_GetObjectItem(root, "filename");
        cJSON *obj_file_size = cJSON_GetObjectItem(root, "file_size");

        if(!obj_crc       || obj_crc->type != cJSON_String ||
           !obj_filename  || obj_filename->type != cJSON_String ||
           !obj_file_size || obj_file_size->type != cJSON_Number)
        {
            LOG_NET("upgrade param invalid\r\n");
            goto exit;
        }

        /* crc 解析为 uint32（8 位 HEX 字符串，大小写均可） */
        ota_new_crc32   = (uint32_t)strtoul(obj_crc->valuestring, NULL, 16);
        ota_new_len     = (uint32_t)obj_file_size->valuedouble;
        ota_filename    = obj_filename->valuestring;

        /* HMAC 签名源串：与网关 build_sign_src 严格对齐（crc 直接用原始字符串） */
        snprintf(tcp_sign_buf_2048, sizeof(tcp_sign_buf_2048),
            "{\"crc\":\"%s\",\"device_id\":\"%s\",\"file_size\":%lu,\"filename\":\"%s\",\"seq\":%lu,\"ts\":%s,\"type\":\"upgrade\"}",
            obj_crc->valuestring,
            g_device_id,
            (unsigned long)ota_new_len,
            ota_filename,
            (unsigned long)curr_seq,
            ts_cmd_str);

        sign_src = tcp_sign_buf_2048;
    }
    else if(strcmp(type->valuestring, "net_test_ctrl") == 0)//【通讯测试模式】运行时模拟离线开关
    {
        cJSON *sim = cJSON_GetObjectItem(root, "offline_sim");
        if(!sim || sim->type != cJSON_Number)
        {
            goto exit;
        }
        offline_sim_req = (int)sim->valuedouble;

        // 字典序：device_id → offline_sim → seq → ts → type
        snprintf(tcp_sign_buf_2048, sizeof(tcp_sign_buf_2048),
            "{\"device_id\":\"%s\",\"offline_sim\":%d,\"seq\":%lu,\"ts\":%s,\"type\":\"net_test_ctrl\"}",
            g_device_id,
            offline_sim_req,
            (unsigned long)curr_seq,
            ts_cmd_str);
        sign_src = tcp_sign_buf_2048;
    }
    else
    {
        goto exit;
    }

    if(sign_src == NULL || strlen(sign_src) == 0)
    {
        goto exit;
    }
    uint8_t calc_hash[32] = {0};
    char calc_sign[9] = {0};
    hmac_sha256_init(&hmac, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac, (const uint8_t *)sign_src, strlen(sign_src));
    hmac_sha256_final(&hmac, calc_hash);
    snprintf(calc_sign, sizeof(calc_sign), "%02X%02X%02X%02X",
            calc_hash[0], calc_hash[1], calc_hash[2], calc_hash[3]);

    //LOG_NET("Calc TCP sign: %s\r\n", calc_sign);         
    if(strcmp(sign->valuestring, calc_sign) != 0)
    {
        LOG_NET("sign check failed!\r\nExpected: %s, Actual: %s\r\n", calc_sign, sign->valuestring);
        goto exit;
    }
    LOG_NET("TCP received message successfully!\r\n");

    //收到上位机任意合法报文，清零心跳丢失计数
    hb_lost_cnt = 0;

    // 判断当前指令类型，state_request 在此处回复应答
    if(strcmp(type->valuestring, "state_request") == 0)
    {
        if(req_inj_id == 0)
        {
            // 请求ID=0：上传全部INJECTOR_CNT个端口
            tcp_send_all_state_response();
        }
        else if(req_inj_id >= 1 && req_inj_id <= INJECTOR_CNT)
        {
            // 上位机ID 1~8 → 数组下标 = ID - 1
            uint16_t port_idx = req_inj_id - 1;
            StateRespParam_t resp_param;
            //填充指定端口数据
            FillStateRespData(&resp_param, port_idx);
            //发送状态响应报文
            tcp_send_state_response(&resp_param);
        }
        else
        {
            LOG_NET("state_request inj_id out of range 1~%d\r\n", INJECTOR_CNT);
        }
    }
    if(strcmp(type->valuestring, "stop_task") == 0)
    {
        // 全局g_task_id非空，且下发task_id和当前运行任务一致
        if(strlen(g_tcp_task_bind.task_id) != 0 && strcmp(g_tcp_task_bind.task_id, g_stop_target_task_id) == 0)
        {
            g_force_stop_task = 1;
            LOG_NET("Valid stop_task cmd matched task_id:%s, trigger emergency stop\r\n", g_stop_target_task_id);
        }
        else
        {
            LOG_NET("stop_task task_id mismatch, current tcp task:%s, req stop:%s\r\n", g_tcp_task_bind.task_id, g_stop_target_task_id);
        }
    }
    if(strcmp(type->valuestring, "device_reboot") == 0)
    {
        // 指令入队，交给重启任务处理
        if(xQueueSend(xRebootCmdQueue, &reboot_cmd, 0) != pdPASS)
        {
            LOG_NET("Reboot cmd queue full, drop command\r\n");
        }
    }
    if(strcmp(type->valuestring, "upgrade") == 0)
    {
        int ota_ret = ota_handle_upgrade_start(ota_new_len, ota_new_crc32,
                                               ota_filename);
        uint8_t ack_status = (ota_ret == 0) ? 0U : (uint8_t)(-ota_ret);
        const char *ack_msg = (ota_ret == 0) ? "upgrade_accepted" : "upgrade_rejected";
        tcp_send_upgrade_ack(ack_status, ack_msg, (ota_ret == 0) ? 60U : 0U);
    }
    if(strcmp(type->valuestring, "net_test_ctrl") == 0)
    {
        // 【通讯测试模式已停用】不再置位模拟离线开关，保持生产行为（online 只看真实连接）
        LOG_NET("[SIM] disabled, net_test_ctrl ignored, tcp_connected=%u\r\n",
                (unsigned)g_tcp_connected);
    }

    // ---- 签名校验已通过：task_order 才实际入队 / 进调度表 ----
    // 关键安全顺序：必须先验签再触发注油动作，否则伪造帧会在验签失败前已排进队列。
    if(strcmp(type->valuestring, "task_order") == 0)
    {
        for(int i = 0; i < g_task_order_cnt; i++)
        {
            TaskOrderInfo_t *p = &g_task_order_buf[i];

            // ---- type=3 分次任务：契约前提校验（必须先于去重检查） ----
            // 复合去重键 (task_id, sub_index) 的正确性依赖"同一轮内 sub_index 唯一且有效"。
            // 网关若漏带 sub_index（缺省 0），同轮第 2..K 批的键会与首批完全相同 → 被 dedup 误杀 → 整轮只注 1/K（漏注）；
            // 若与 type=1/2/4 同 task_id 还会互相误杀。
            // 故显式校验：task_type=3 时必须 1 <= sub_index <= sub_total，否则【拒绝该批并上报失败】
            //   （宁可在契约违规时显式报错，也不 silently 漏注）。
            // 位置必须在 dedup_is_duplicate【前】：若放在之后，非法批会被上一批的键误判为"重传"而静默跳过，
            //   错被掩盖、网关收不到失败上报。
            if(p->task_type == 3 && (p->sub_index < 1 || p->sub_index > p->sub_total))
            {
                LOG_NET("split task invalid sub_index, reject: task_id=%s sub_index=%u sub_total=%u\r\n",
                        p->task_id, p->sub_index, p->sub_total);
                tcp_report_fail(p->task_id, p->inj_id, 8, "Invalid split task sub_index !");
                continue;
            }

            // 去重：同一子任务（task_id + sub_index）重传则跳过，防止重复注油（§4.2-6 / §6.2）
            if(dedup_is_duplicate(p->task_id, p->sub_index))
            {
                LOG_NET("task_order dedup skip: task_id=%s sub_index=%u\r\n", p->task_id, p->sub_index);
                continue;
            }
            // 注：去重键一律在【本任务成功被受理之后】才落（type=3 = 入表成功，见下方 type3 分支的 else；
            //   type=1/2/4 = 入队成功，见下方 else 分支）：若先落键而受理失败（表满/队列满），该任务会被
            //   去重环记住、网关重传被 dedup_is_duplicate 拦下 → 永久丢失（且网关收不到失败上报）。
            // 去重键 = (task_id, sub_index)：type=1/2/4 不携带 sub_index（契约 §2.2，仅 type=3 携带），
            //   故其键退化为单 task_id —— 一轮只有一个实体任务，单键正是应有的粒度。

            if(p->task_type == 3)
            {
                // 捕获离线轮次计划：在线收到分次批即记录【本注油点】的轮次配置，供离线期按 adj_period_sec 自行整批注油（§6.9）。
                // 2026-10-30 由单实例改为按 inj_id-1 分槽（每点一份）：原实现只有一份全局配置，8 个注油点各自下发
                //   分次批时会因 task_id 变化互相整份覆盖，最终只剩最后一个点保有离线自注油能力，其余 7 点离线期完全不注油。
                // 现轮界以【本槽自己的 task_id】判定：同槽 task_id 变化 = 该点的新一轮；不同槽互不影响。
                //   故同时兼容"一个 task_id 跨多点下发"与"每点独立 task_id"两种网关风格。
                if(p->inj_id >= 1 && p->inj_id <= INJECTOR_CNT)
                {
                    OfflineRoundSched_t *r = &g_offline_round_sched[p->inj_id - 1];
                    // 本槽首次见到该 task_id = 该点新一轮起点，记录轮起始参考时刻
                    uint8_t new_round = (r->valid == 0) ||
                                        (strncmp(r->task_id, p->task_id, TASK_ID_LEN - 1) != 0);
                    if(new_round)
                    {
                        r->valid          = 1;
                        r->inj_id         = p->inj_id;
                        r->total_x10      = p->total_x10;
                        r->adj_period_sec = p->adj_period_sec;
                        strncpy(r->task_id, p->task_id, TASK_ID_LEN - 1);
                        r->task_id[TASK_ID_LEN - 1] = '\0';
                        r->last_fire_unix = (p->exec_at > 0) ? (uint32_t)p->exec_at
                                                            : (uint32_t)Get_Unix_Second();
                    }
                    else
                    {
                        // 同轮后续批：刷新配置（total_x10/adj_period_sec 可能更新），不重置轮起点；
                        // 迟到的首批量(sub_index==1)用其 exec_at 校正轮起点
                        r->total_x10      = p->total_x10;
                        r->adj_period_sec = p->adj_period_sec;
                        if(p->sub_index == 1 && p->exec_at > 0)
                            r->last_fire_unix = (uint32_t)p->exec_at;
                    }
                }
                else
                {
                    LOG_NET("split task invalid inj_id, skip offline round capture: inj_id=%u task_id=%s\r\n",
                            p->inj_id, p->task_id);
                }

                // 分次任务：进调度表，由 task_scheduler_task 在 exec_at 到点触发；不立即执行、不改周期配置
                // 入表失败（表满）必须像 type1/2/4 槽满那样上报失败，让网关知道该批未排上程、可重试；
                //   否则网关只看到"没回包"，会一直等到看门狗超时才处理（契约 §4.2-7）。
                //   注意：此处尚未 dedup_mark（见下方 else 分支），故网关重传时该批仍可重新入表（若此时有空位）。
                if(sched_add_split_task(p) != 0)
                {
                    LOG_NET("sched_list full, drop split task: task_id=%s sub_index=%u\r\n", p->task_id, p->sub_index);
                    tcp_report_fail(p->task_id, p->inj_id, 9, "The task list is full !");
                }
                else
                {
                    // 入表成功后才落去重键：若先落键而入表失败，该批会被去重环记住、
                    //   网关重传将被 dedup_is_duplicate 拦下 → 该批永久丢失（且网关收不到失败上报）。
                    dedup_mark(p->task_id, p->sub_index);
                    LOG_NET("split task scheduled: task_id=%s inj_id=%u inj_v=%lu exec_at=%lu sub=%u/%u\r\n",
                        p->task_id, p->inj_id, (unsigned long)p->inj_v, (unsigned long)p->exec_at, p->sub_index, p->sub_total);
                }
            }
            else
            {
                // task_type 1/2/4：保持旧逻辑，立即入队由 TCP_task_processing_task 处理（含周期配置更新）
                // 注：分次字段（task_type/exec_at/sub_index/...）属下行 task_order 语义，由 TaskOrderInfo_t 承载，
                //     此处不再向 TaskInfo_t 冗余搬运（TaskInfo_t 侧零读取）。
                TaskInfo_t item;
                memset(&item, 0, sizeof(TaskInfo_t)); // 先清空，防止脏数据
                item.inj_id = p->inj_id;
                item.inj_ts = p->inj_ts;
                item.inj_v  = p->inj_v;
                //拷贝task_id，截断保护
                strncpy(item.task_id, p->task_id, TASK_ID_LEN - 1);
                item.task_id[TASK_ID_LEN - 1] = '\0';
                // 入队，超时10ms
                if(xQueueSend(xTcpTaskQueue, &item, pdMS_TO_TICKS(10)) == pdPASS)
                {
                    // 入队【成功之后】才落去重键（与 type=3 的"入表成功后落键"同一原则）：
                    //   若先落键而入队失败（队列满），该任务会被去重环记住 → 网关重传被 dedup_is_duplicate
                    //   拦下 → 任务永久丢失，且网关收不到任何失败上报。
                    // 去重键用 p->sub_index（type=1/2/4 恒为 0，等价于单 task_id 键）：
                    //   必须与上方 dedup_is_duplicate 的检查键完全一致，否则检查查 (task_id,5) 而落键写
                    //   (task_id,0) 会导致去重失效、并污染 type=1/2/4 的键空间。
                    // 语义：同一 task_id 的重传帧被拦下 → 防止重复注油（契约 §4.2-6）。
                    dedup_mark(p->task_id, p->sub_index);
                    LOG_NET("tcp task queued: task_id=%s inj_id=%u inj_v=%lu inj_ts=%lu\r\n",
                        p->task_id, p->inj_id, (unsigned long)p->inj_v, (unsigned long)p->inj_ts);
                }
                else
                {
                    // 队列满：入队失败，不落去重键 → 网关重传仍可重新入队（不因一次拥塞永久丢任务）。
                    LOG_NET("tcp task queue full, drop task: task_id=%s inj_id=%u\r\n",
                        p->task_id, p->inj_id);
                }
            }
        }
    }

exit:
    if(temp_sign != NULL)
    {
        cJSON_Delete(temp_sign);
    }
    if(sign_src != tcp_sign_buf_2048 && sign_src != NULL)
    {
        cJSON_PortFree(sign_src);
    }
    cJSON_Delete(root);
}


/**
 * @brief TCP 连上后发送 register 注册报文（seq 复位为 1）
 */
static void tcp_send_register(void)
{
    if(tcp_pcb == NULL || g_tcp_connected !=1)
    {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    uint64_t ts = Get_Unix_Second();
    char mac_str[32] = {0};
    uint8_t *mac = gnetif.hwaddr;

    snprintf(mac_str, sizeof(mac_str), "%02X:%02X:%02X:%02X:%02X:%02X",
             mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    memset(sign_buf_register, 0, sizeof(sign_buf_register));
    char ts_online_str[21] = {0};
    uint64_to_str(ts, ts_online_str);
    g_tcp_seq=1; //注册报文seq固定为1，后续正常递增
    snprintf(sign_buf_register, sizeof(sign_buf_register) - 1,
        "{\"device_id\":\"%s\",\"firmware_ver\":\"%s\",\"mac\":\"%s\",\"model\":\"%s\",\"seq\":%lu,\"ts\":%s,\"type\":\"register\"}",
        g_device_id,
        DEVICE_FW_VER,
        mac_str,
        DEVICE_MODEL,
        (unsigned long)g_tcp_seq,
        ts_online_str);
    //LOG_NET("TCP Sorted register JSON:\r\n%s\r\n", sign_buf_register);

    uint8_t hash[32] = {0};
    HMAC_SHA256_CTX hmac_local;
    hmac_sha256_init(&hmac_local, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac_local, (const uint8_t *)sign_buf_register, strlen(sign_buf_register));
    hmac_sha256_final(&hmac_local, hash);

    char sign_str[9] = {0};
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X",
             hash[0], hash[1], hash[2], hash[3]);

    cJSON_AddStringToObject(root, "type", "register");
    cJSON_AddStringToObject(root, "device_id", g_device_id);
    cJSON_AddStringToObject(root, "mac", mac_str);
    cJSON_AddStringToObject(root, "model", DEVICE_MODEL);
    cJSON_AddStringToObject(root, "firmware_ver", DEVICE_FW_VER);
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddNumberToObject(root, "seq", g_tcp_seq);
    cJSON_AddStringToObject(root, "sign", sign_str);

    char *str = cJSON_PrintUnformatted(root);
    if(str)
    {
        // 使用队列投递，不再直接调用 tcp_send_str
        tcp_send_msg_t msg;
        msg.data = (char *)pvPortMalloc(strlen(str) + 1);
        if(msg.data) {
            strcpy(msg.data, str);
            if(xQueueSend(tcp_send_queue, &msg, 0) != pdPASS) {
                vPortFree(msg.data);          // 队列满，丢弃
                LOG_NET("TCP send queue full, drop register");
            }
        }
        cJSON_PortFree(str);
        g_tcp_seq++;
    }
    cJSON_Delete(root);
}


/**
 * @brief 批量组包并上报 execute_result 执行结果
 * @param info_arr 执行结果数组
 * @param arr_len 数组元素个数
 */
void tcp_send_execute_result(ExecuteResultInfo_t *info_arr, uint16_t arr_len)
{
    if(tcp_pcb == NULL || g_tcp_connected != 1)
    {
        return;
    }
    if(info_arr == NULL || arr_len == 0)
    {
        LOG_NET("execute result array is empty!\r\n");
        return;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *task_info_arr = cJSON_CreateArray();
    uint64_t ts = Get_Unix_Second();

    // 填充数组子项，内部字段严格字典序
    for (uint16_t i = 0; i < arr_len; i++)
    {
        cJSON *item = cJSON_CreateObject();
        
        cJSON_AddNumberToObject(item, "actual_volume",   info_arr[i].actual_volume);
        // 失败时追加错误字段，字典序保持正确
        if(info_arr[i].execute_result == 3)
        {
            cJSON_AddNumberToObject(item, "error_code", info_arr[i].error_code);
            cJSON_AddStringToObject(item, "error_msg", info_arr[i].error_msg);
        }
        cJSON_AddNumberToObject(item, "execute_result", info_arr[i].execute_result);
        cJSON_AddNumberToObject(item, "inj_id",          info_arr[i].inj_id);
        // 分次回报：仅在线分次（type3 且 sub_total>0）原样回显 task_order 下发的 sub_index/sub_total
        if(info_arr[i].sub_total > 0)
        {
            cJSON_AddNumberToObject(item, "sub_index",   info_arr[i].sub_index);
            cJSON_AddNumberToObject(item, "sub_total",   info_arr[i].sub_total);
        }
        cJSON_AddStringToObject(item, "task_id",         info_arr[i].task_id);
        cJSON_AddNumberToObject(item, "valve_act_tm",    info_arr[i].valve_act_tm);
        cJSON_AddNumberToObject(item, "valve_hum",       info_arr[i].valve_hum);
        cJSON_AddNumberToObject(item, "valve_temp",      info_arr[i].valve_temp);
        cJSON_AddNumberToObject(item, "valve_total_tm",  info_arr[i].valve_total_tm);

        cJSON_AddItemToArray(task_info_arr, item);
    }

    // 顶层根节点 严格字典序，不含sign
    cJSON_AddStringToObject(root, "device_id", g_device_id);
    cJSON_AddNumberToObject(root, "seq", g_tcp_seq);
    cJSON_AddItemToObject(root, "task_info", task_info_arr);
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddStringToObject(root, "type", "execute_result");

    // 生成无签名字符串，计算HMAC
    char *json_no_sign = cJSON_PrintUnformatted(root);
    if (json_no_sign == NULL)
    {
        cJSON_Delete(root);
        return;
    }

    // HMAC-SHA256 计算签名（hmac改为局部变量，避免并发踩踏）
    uint8_t hash[32] = {0};
    HMAC_SHA256_CTX hmac_local;
    hmac_sha256_init(&hmac_local, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac_local, (const uint8_t *)json_no_sign, strlen(json_no_sign));
    hmac_sha256_final(&hmac_local, hash);

    char sign_str[9] = {0};
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X",
             hash[0], hash[1], hash[2], hash[3]);

    // 末尾追加sign字段
    cJSON_AddStringToObject(root, "sign", sign_str);

    // 发送报文
    char *str = cJSON_PrintUnformatted(root);
    if(str) 
    {
        // 使用队列投递，不再直接调用 tcp_send_str
        tcp_send_msg_t msg;
        msg.data = (char *)pvPortMalloc(strlen(str) + 1);
        if(msg.data) {
            strcpy(msg.data, str);
            if(xQueueSend(tcp_send_queue, &msg, 0) != pdPASS) {
                vPortFree(msg.data);          // 队列满，丢弃
                LOG_NET("TCP send queue full, drop execute_result");
            }
        }
        cJSON_PortFree(str);   // 释放 cJSON 生成的原始字符串
        g_tcp_seq++;
    }

    cJSON_PortFree(json_no_sign);
    cJSON_Delete(root);
}


/**
 * @brief 回复 device_reboot_ack（接受 / 拒绝 / 忙碌）
 * @param status 0-接受 1-拒绝 2-设备忙碌
 * @param message 状态描述字符串
 * @param estimated_duration 预计重启耗时（秒）
 */
void tcp_send_device_reboot_ack(uint8_t status, const char *message, uint32_t estimated_duration)
{
    if(tcp_pcb == NULL || g_tcp_connected != 1)
    {
        return;
    }

    cJSON *root = cJSON_CreateObject();
    uint64_t ts = Get_Unix_Second();

    // 顶层字段严格字典序：device_id → estimated_duration → message → seq → status → ts → type
    cJSON_AddStringToObject(root, "device_id", g_device_id);
    cJSON_AddNumberToObject(root, "estimated_duration", estimated_duration);
    cJSON_AddStringToObject(root, "message", message);
    cJSON_AddNumberToObject(root, "seq", g_tcp_seq);
    cJSON_AddNumberToObject(root, "status", status);
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddStringToObject(root, "type", "device_reboot_ack");

    // 生成无签名字符串，计算HMAC
    char *json_no_sign = cJSON_PrintUnformatted(root);
    if (json_no_sign == NULL)
    {
        cJSON_Delete(root);
        return;
    }

    uint8_t hash[32] = {0};
    HMAC_SHA256_CTX hmac_local;
    hmac_sha256_init(&hmac_local, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac_local, (const uint8_t *)json_no_sign, strlen(json_no_sign));
    hmac_sha256_final(&hmac_local, hash);

    char sign_str[9] = {0};
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X",
             hash[0], hash[1], hash[2], hash[3]);

    // 末尾追加sign字段
    cJSON_AddStringToObject(root, "sign", sign_str);

    // 发送报文
    char *str = cJSON_PrintUnformatted(root);
    if(str)
    {
        // 使用队列投递，不再直接调用 tcp_send_str
        tcp_send_msg_t msg;
        msg.data = (char *)pvPortMalloc(strlen(str) + 1);
        if(msg.data) {
            strcpy(msg.data, str);
            if(xQueueSend(tcp_send_queue, &msg, 0) != pdPASS) {
                vPortFree(msg.data);          // 队列满，丢弃
                LOG_NET("TCP send queue full, drop device_reboot_ack");
            }
        }
        cJSON_PortFree(str);   // 投递后再释放 cJSON 字符串
        g_tcp_seq++;
    }

    cJSON_PortFree(json_no_sign);
    cJSON_Delete(root);
}


/**
 * @brief 回复 upgrade_ack（接受 / 拒绝 / 忙碌）
 * @param status 0-接受 1-拒绝 2-设备忙碌
 * @param message 状态描述字符串
 * @param estimated_duration 预计升级耗时（秒）
 */
void tcp_send_upgrade_ack(uint8_t status, const char *message, uint32_t estimated_duration)
{
    if(tcp_pcb == NULL || g_tcp_connected != 1)
    {
        return;
    }

    cJSON *root = cJSON_CreateObject();
    uint64_t ts = Get_Unix_Second();

    // 顶层字段严格字典序：device_id → estimated_duration → message → seq → status → ts → type
    cJSON_AddStringToObject(root, "device_id", g_device_id);
    cJSON_AddNumberToObject(root, "estimated_duration", estimated_duration);
    cJSON_AddStringToObject(root, "message", message);
    cJSON_AddNumberToObject(root, "seq", g_tcp_seq);
    cJSON_AddNumberToObject(root, "status", status);
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddStringToObject(root, "type", "upgrade_ack");

    // 生成无签名字符串，计算HMAC
    char *json_no_sign = cJSON_PrintUnformatted(root);
    if (json_no_sign == NULL)
    {
        cJSON_Delete(root);
        return;
    }

    uint8_t hash[32] = {0};
    HMAC_SHA256_CTX hmac_local;
    hmac_sha256_init(&hmac_local, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac_local, (const uint8_t *)json_no_sign, strlen(json_no_sign));
    hmac_sha256_final(&hmac_local, hash);

    char sign_str[9] = {0};
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X",
             hash[0], hash[1], hash[2], hash[3]);

    // 末尾追加sign字段
    cJSON_AddStringToObject(root, "sign", sign_str);

    // 发送报文
    char *str = cJSON_PrintUnformatted(root);
    if(str)
    {
        // 使用队列投递，不再直接调用 tcp_send_str
        tcp_send_msg_t msg;
        msg.data = (char *)pvPortMalloc(strlen(str) + 1);
        if(msg.data) {
            strcpy(msg.data, str);
            if(xQueueSend(tcp_send_queue, &msg, 0) != pdPASS) {
                vPortFree(msg.data);          // 队列满，丢弃
                LOG_NET("TCP send queue full, drop upgrade_ack");
            }
        }
        cJSON_PortFree(str);   // 投递后再释放 cJSON 字符串
        g_tcp_seq++;
    }

    cJSON_PortFree(json_no_sign);
    cJSON_Delete(root);
}


/* ===================== OTA 状态/结果上报（upgrade_status / upgrade_result） ===================== */
#define KV_KEY_OTA_OLDVER  "ota_oldver"
#define KV_KEY_OTA_RESULT  "ota_result"
#define OTA_RESULT_MAGIC   0x4F544152UL   /* "OTAR" */


/**
 * @brief 持久化升级前固件版本号，供 upgrade_result 使用
 * @param ver 升级前固件版本号字符串
 */
void tcp_store_ota_old_version(const char *ver)
{
    if (ver == NULL)
    {
        return;
    }
    taskENTER_CRITICAL();
    fdb_kv_set(&reboot_kvdb, KV_KEY_OTA_OLDVER, ver);
    taskEXIT_CRITICAL();
}


/**
 * @brief 上报升级过程 upgrade_status（未连网直接丢弃）
 * @param status_str 升级阶段状态串
 * @param message 状态描述字符串
 */
void tcp_report_upgrade_status(const char *status_str, const char *message)
{
    if (tcp_pcb == NULL || g_tcp_connected != 1)
    {
        return;
    }
    if (status_str == NULL) status_str = "";
    if (message == NULL)    message = "";

    cJSON *root = cJSON_CreateObject();
    uint64_t ts = Get_Unix_Second();

    cJSON_AddStringToObject(root, "device_id", g_device_id);
    cJSON_AddStringToObject(root, "message", message);
    cJSON_AddNumberToObject(root, "seq", g_tcp_seq);
    cJSON_AddStringToObject(root, "status", status_str);
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddStringToObject(root, "type", "upgrade_status");

    char *json_no_sign = cJSON_PrintUnformatted(root);
    if (json_no_sign == NULL)
    {
        cJSON_Delete(root);
        return;
    }
    uint8_t hash[32] = {0};
    HMAC_SHA256_CTX hmac_local;
    hmac_sha256_init(&hmac_local, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac_local, (const uint8_t *)json_no_sign, strlen(json_no_sign));
    hmac_sha256_final(&hmac_local, hash);
    char sign_str[9] = {0};
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X",
             hash[0], hash[1], hash[2], hash[3]);
    cJSON_AddStringToObject(root, "sign", sign_str);

    char *str = cJSON_PrintUnformatted(root);
    if (str)
    {
        tcp_send_msg_t msg;
        msg.data = (char *)pvPortMalloc(strlen(str) + 1);
        if (msg.data)
        {
            strcpy(msg.data, str);
            if (xQueueSend(tcp_send_queue, &msg, 0) != pdPASS)
            {
                vPortFree(msg.data);
                LOG_NET("TCP send queue full, drop upgrade_status");
            }
        }
        cJSON_PortFree(str);
        g_tcp_seq++;
    }
    cJSON_PortFree(json_no_sign);
    cJSON_Delete(root);
}


/**
 * @brief 内部组包并发送 upgrade_result（含新旧版本号）
 * @param b 持久化的升级结果数据
 */
static void send_upgrade_result_now(const ota_result_blob_t *b)
{
    if (tcp_pcb == NULL || g_tcp_connected != 1)
    {
        return;
    }
    char old_ver[16] = {0};
    char *p = fdb_kv_get(&reboot_kvdb, KV_KEY_OTA_OLDVER);
    if (p)
    {
        strncpy(old_ver, p, sizeof(old_ver) - 1);
    }
    uint64_t ts = Get_Unix_Second();

    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "device_id", g_device_id);
    cJSON_AddStringToObject(root, "message", b->message);
    cJSON_AddStringToObject(root, "model", DEVICE_MODEL);
    cJSON_AddStringToObject(root, "new_version", b->new_version);
    cJSON_AddStringToObject(root, "old_version", old_ver);
    cJSON_AddNumberToObject(root, "result", b->result);
    cJSON_AddNumberToObject(root, "seq", g_tcp_seq);
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddStringToObject(root, "type", "upgrade_result");

    char *json_no_sign = cJSON_PrintUnformatted(root);
    if (json_no_sign == NULL)
    {
        cJSON_Delete(root);
        return;
    }
    uint8_t hash[32] = {0};
    HMAC_SHA256_CTX hmac_local;
    hmac_sha256_init(&hmac_local, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac_local, (const uint8_t *)json_no_sign, strlen(json_no_sign));
    hmac_sha256_final(&hmac_local, hash);
    char sign_str[9] = {0};
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X",
             hash[0], hash[1], hash[2], hash[3]);
    cJSON_AddStringToObject(root, "sign", sign_str);

    char *str = cJSON_PrintUnformatted(root);
    if (str)
    {
        tcp_send_msg_t msg;
        msg.data = (char *)pvPortMalloc(strlen(str) + 1);
        if (msg.data)
        {
            strcpy(msg.data, str);
            if (xQueueSend(tcp_send_queue, &msg, 0) != pdPASS)
            {
                vPortFree(msg.data);
                LOG_NET("TCP send queue full, drop upgrade_result");
            }
        }
        cJSON_PortFree(str);
        g_tcp_seq++;
    }
    cJSON_PortFree(json_no_sign);
    cJSON_Delete(root);
}


/**
 * @brief 上报升级结果；未连网则缓存到 FlashDB 待补发
 * @param result 升级结果（0=成功）
 * @param message 结果描述字符串
 */
void tcp_report_upgrade_result(uint8_t result, const char *message)
{
    ota_result_blob_t blob_data = {0};
    blob_data.magic      = OTA_RESULT_MAGIC;
    blob_data.result     = result;
    if (message)   strncpy(blob_data.message,   message,   sizeof(blob_data.message)   - 1);
    strncpy(blob_data.new_version, DEVICE_FW_VER, sizeof(blob_data.new_version) - 1);

    if (tcp_pcb == NULL || g_tcp_connected != 1)
    {
        struct fdb_blob blob_obj;
        fdb_blob_t blob = &blob_obj;
        blob->buf = (uint8_t *)&blob_data;
        blob->size = sizeof(blob_data);
        taskENTER_CRITICAL();
        fdb_kv_set_blob(&reboot_kvdb, KV_KEY_OTA_RESULT, blob);
        taskEXIT_CRITICAL();
        LOG_NET("ota result pending (not connected), cached\r\n");
        g_ota_result_pending = 1;
        return;
    }
    send_upgrade_result_now(&blob_data);
}


/**
 * @brief TCP 连上后补发缓存的 upgrade_result 并清缓存
 */
void upgrade_result_check_and_report(void)
{
    ota_result_blob_t info = {0};
    struct fdb_blob blob_obj;
    fdb_blob_t blob = &blob_obj;
    blob->buf = (uint8_t *)&info;
    blob->size = sizeof(info);

    size_t read_len = fdb_kv_get_blob(&reboot_kvdb, KV_KEY_OTA_RESULT, blob);
    if (read_len == 0)
    {
        g_ota_result_pending = 0;
        return;
    }
    if (info.magic != OTA_RESULT_MAGIC)
    {
        fdb_kv_del(&reboot_kvdb, KV_KEY_OTA_RESULT);
        g_ota_result_pending = 0;
        return;
    }
    send_upgrade_result_now(&info);
    fdb_kv_del(&reboot_kvdb, KV_KEY_OTA_RESULT);
    g_ota_result_pending = 0;
    LOG_NET("upgrade_result flushed after connect\r\n");
}


/**
 * @brief 上报主动重启完成结果（含原因与 uptime）
 * @param result 重启结果（0=成功）
 * @param message 结果描述字符串
 * @param reason 重启原因
 * @param uptime 开机运行时长（秒）
 */
void tcp_send_device_reboot_result(uint8_t result, const char *message, const char *reason, uint32_t uptime)
{
    if(tcp_pcb == NULL || g_tcp_connected != 1)
    {
        return;
    }
    cJSON *root = cJSON_CreateObject();
    uint64_t ts = Get_Unix_Second();

    // 严格字典序：device_id → message → reason → result → seq → ts → type → uptime
    cJSON_AddStringToObject(root, "device_id", g_device_id);
    cJSON_AddStringToObject(root, "message", message);
    cJSON_AddStringToObject(root, "reason", reason);
    cJSON_AddNumberToObject(root, "result", result);
    cJSON_AddNumberToObject(root, "seq", g_tcp_seq);
    cJSON_AddNumberToObject(root, "ts", ts);
    cJSON_AddStringToObject(root, "type", "device_reboot_result");
    cJSON_AddNumberToObject(root, "uptime", uptime);

    char *json_no_sign = cJSON_PrintUnformatted(root);
    if (!json_no_sign)
    {
        cJSON_Delete(root);
        return;
    }

    uint8_t hash[32] = {0};
    HMAC_SHA256_CTX hmac_local;
    hmac_sha256_init(&hmac_local, (const uint8_t *)HMAC_KEY, strlen(HMAC_KEY));
    hmac_sha256_update(&hmac_local, (const uint8_t *)json_no_sign, strlen(json_no_sign));
    hmac_sha256_final(&hmac_local, hash);

    char sign_str[9] = {0};
    snprintf(sign_str, sizeof(sign_str), "%02X%02X%02X%02X", hash[0], hash[1], hash[2], hash[3]);
    cJSON_AddStringToObject(root, "sign", sign_str);

    char *send_buf = cJSON_PrintUnformatted(root);
    if(send_buf)
    {
        // 使用队列投递，不再直接调用 tcp_send_str
        tcp_send_msg_t msg;
        msg.data = (char *)pvPortMalloc(strlen(send_buf) + 1);
        if(msg.data) {
            strcpy(msg.data, send_buf);
            if(xQueueSend(tcp_send_queue, &msg, 0) != pdPASS) {
                vPortFree(msg.data);          // 队列满，丢弃
                LOG_NET("TCP send queue full, drop device_reboot_result");
            }
        }
        cJSON_PortFree(send_buf);
        g_tcp_seq++;
    }
    cJSON_PortFree(json_no_sign);
    cJSON_Delete(root);
}


/**
 * @brief 统一封装失败 execute_result 上报（错误码 + 描述）
 * @param task_id 任务 ID
 * @param inj_id 注油口 ID 1~8
 * @param err_code 错误码
 * @param err_msg 错误描述字符串
 */
static void tcp_report_fail(const char *task_id, uint8_t inj_id, uint8_t err_code, const char *err_msg)
{
    ExecuteResultInfo_t exec_info; // 局部变量，栈内分配，无并发风险
    memset(&exec_info, 0, sizeof(exec_info));

    // 安全拷贝task_id
    if (task_id != NULL)
    {
        strncpy(exec_info.task_id, task_id, sizeof(exec_info.task_id) - 1);
    }
    else
    {
        strncpy(exec_info.task_id, "0", sizeof(exec_info.task_id) - 1);
    }
    exec_info.task_id[sizeof(exec_info.task_id) - 1] = '\0';

    exec_info.inj_id = inj_id;
    exec_info.actual_volume = 0;
    exec_info.valve_act_tm = 0;
    exec_info.valve_total_tm = 0;

    // 读取TimeSyncTask定时刷新的全局温湿度缓存（放大10倍整型）
    exec_info.valve_temp = g_sht40_temp_cache;
    exec_info.valve_hum  = g_sht40_hum_cache;

    exec_info.execute_result = 3;
    exec_info.error_code = err_code;
    strncpy(exec_info.error_msg, err_msg, sizeof(exec_info.error_msg) - 1);
    exec_info.error_msg[sizeof(exec_info.error_msg) - 1] = '\0';

    tcp_send_execute_result(&exec_info, 1U);
}


/**
 * @brief 分次批次超时丢弃上报：execute_result=3 失败帧，错误码12，回填 sub_index/sub_total 供网关定位批次。
 *        由 task_scheduler_task 超时丢弃分支调用：到点后超过 SPLIT_EXEC_TIMEOUT_SEC(10s) 仍未触发即丢弃。
 *        不再按"超时当下状态"细分原因（瞬时值不代表 10s 内未执行的原因）；运行模式由
 *        error_msg 的 running_mode 带出（忙闲状态不上报）。离线时由 tcp_send_execute_result 的
 *        g_tcp_connected 守卫静默丢弃（契约：离线免回报）
 * @param s 被丢弃的调度表项（须仍有效，调用方在清空表项前调用）
 */
static void tcp_report_split_timeout(const SplitTaskSched_t *s)
{
    ExecuteResultInfo_t exec_info; // 局部变量，栈内分配，无并发风险
    memset(&exec_info, 0, sizeof(exec_info));

    strncpy(exec_info.task_id, s->task_id, sizeof(exec_info.task_id) - 1);
    exec_info.task_id[sizeof(exec_info.task_id) - 1] = '\0';

    exec_info.inj_id    = s->inj_id;
    exec_info.execute_result = 3;          // 失败帧
    exec_info.error_code     = 12;         // 分次批次执行超时丢弃
    // 失败描述带当前运行模式，便于现场定位为何到点后 10s 仍未触发
    snprintf(exec_info.error_msg, sizeof(exec_info.error_msg),
             "The split task execution time expired ! (running_mode=%u)",
             (unsigned)main_sys_status.running_mode);
    exec_info.error_msg[sizeof(exec_info.error_msg) - 1] = '\0';

    // 回填分次索引：sub_total>0 时组包函数会原样带出 sub_index/sub_total
    exec_info.sub_index = s->sub_index;
    exec_info.sub_total = s->sub_total;

    exec_info.valve_temp = g_sht40_temp_cache;
    exec_info.valve_hum  = g_sht40_hum_cache;

    tcp_send_execute_result(&exec_info, 1U);
}


/**
 * @brief 消费 xTcpTaskQueue：校验就绪/忙、更新配置、投递注油任务
 * @param argument FreeRTOS 线程参数（未使用）
 */
void TCP_task_processing_task(void *argument)
{
    TaskInfo_t recv_item={0};
    memset(&task_object_list[3], 0, sizeof(_TASK_OBJECT));//将任务列表3清零
    while(1)
    {
        if(xQueueReceive(xTcpTaskQueue, &recv_item, portMAX_DELAY) == pdPASS)
        {
            // 只有系统就绪模式才处理任务，其他模式直接丢弃
            if(main_sys_status.running_mode != SYS_MODE_READY)
            {
                char err_msg[80];
                snprintf(err_msg, sizeof(err_msg), "The system is not ready ! (running_mode=%u)",
                         (unsigned)main_sys_status.running_mode);
                LOG_NET("System not ready mode, discard tcp task: inj= %u; vol= %lu; inj_ts= %lu; task_id= %s\r\n",
                    recv_item.inj_id, (unsigned long)recv_item.inj_v, (unsigned long)recv_item.inj_ts, recv_item.task_id);
//-------------------------------失败上报------------------------------------------------------------------------------------------------    
                tcp_report_fail(recv_item.task_id, recv_item.inj_id, 6, err_msg);
//-------------------------------------------------------------------------------------------------------------------------------
                continue;
            }

            if(main_sys_status.is_Busy)
            {
                char err_msg[80];
                snprintf(err_msg, sizeof(err_msg), "The system is busy !");
                LOG_NET("System busy, discard tcp task: inj= %u; vol= %lu; inj_ts= %lu; task_id= %s\r\n",
                    recv_item.inj_id, (unsigned long)recv_item.inj_v, (unsigned long)recv_item.inj_ts, recv_item.task_id);
//-------------------------------失败上报------------------------------------------------------------------------------------------------    
                tcp_report_fail(recv_item.task_id, recv_item.inj_id, 7, err_msg);
//-------------------------------------------------------------------------------------------------------------------------------
                continue;
            }

//             if(main_sys_status.p_model.status != MOTOR_STATUS_READY || main_sys_status.q_model.motor_status != MOTOR_STATUS_READY || main_sys_status.q_model.sen_status != SENSOR_STATUS_READY)//P、Q、传感器未就绪
//             {
//                 LOG_NET("main_sys_status.p_model.status = %d\r\n", main_sys_status.p_model.status);
//                 LOG_NET("main_sys_status.q_model.motor_status = %d\r\n", main_sys_status.q_model.motor_status);
//                 LOG_NET("main_sys_status.q_model.sen_status = %d\r\n", main_sys_status.q_model.sen_status);
// //-------------------------------失败上报------------------------------------------------------------------------------------------------    
//                 memset(&exec_info, 0, sizeof(ExecuteResultInfo_t));
//                 strncpy(exec_info.task_id, recv_item.task_id, sizeof(exec_info.task_id)-1);
//                 exec_info.task_id[sizeof(exec_info.task_id)-1] = '\0';
//                 exec_info.inj_id = recv_item.inj_id;

//                 exec_info.actual_volume = 0;      // 实际总出油量
//                 exec_info.valve_act_tm = (uint16_t)0;
//                 exec_info.valve_total_tm = (uint16_t)0;

//                 exec_info.valve_temp = 45;
//                 exec_info.valve_hum = 38;
//                 exec_info.execute_result = 3;//错误
//                 exec_info.error_code = 8;//错误码
//                 strncpy(exec_info.error_msg, "Motor and sensor status not ready !", sizeof(exec_info.error_msg)-1);
//                 exec_info.error_msg[sizeof(exec_info.error_msg)-1] = '\0';
//                 tcp_send_execute_result(&exec_info, 1U);
// //-------------------------------------------------------------------------------------------------------------------------------
//             }

            uint8_t config_changed = 0; // 配置变更标记，统一触发一次保存
            // ========== 1. 更新注油间隔配置 ==========
            if(recv_item.inj_ts > 0)
            {
                uint8_t inj_id = recv_item.inj_id;
                // 校验出油口ID合法性 1~injector_count
                if(inj_id >= 1 && inj_id <= injector_count)
                {
                    uint8_t tag = inj_id - 1;
                    uint64_t new_sec = recv_item.inj_ts;
                    // 合法区间：5秒 ~ 40天
                    if(new_sec >= 5 && new_sec <= 3456000)
                    {
                        if(injector_config.injector[tag].interval != new_sec)
                        {
                            injector_config.injector[tag].interval = new_sec;
                            LOG_NET("TCP update injector%d auto interval to %llu s\r\n", inj_id, new_sec);
                            config_changed = 1;
                        }
                    }
                    else
                    {
                        LOG_NET("TCP invalid interval inj%d, ts_sec:%llu\r\n", inj_id, new_sec);
                    }
                }
                else
                {
                    LOG_NET("TCP modify interval invalid inj_id:%d\r\n", inj_id);
                }
            }

            // ========== 2. 新增：同步更新注油量配置 ==========
            if(recv_item.inj_v > 0)
            {
                uint8_t inj_id = recv_item.inj_id;
                // 复用出油口ID合法性校验，与间隔逻辑保持一致
                if(inj_id >= 1 && inj_id <= injector_count)
                {
                    uint8_t tag = inj_id - 1;
                    // 请根据 recv_item.inj_v 的实际类型调整，如 uint16_t
                    uint32_t new_volume = recv_item.inj_v;
                    // 注油量合法量程，请根据硬件实际参数修改上下限
                    const uint32_t VOLUME_MIN = 1;
                    const uint32_t VOLUME_MAX = 60000;
                    
                    if(new_volume >= VOLUME_MIN && new_volume <= VOLUME_MAX)
                    {
                        if(injector_config.injector[tag].volume != new_volume)
                        {
                            injector_config.injector[tag].volume = new_volume;
                            LOG_NET("TCP update injector%u config volume to %lu mL\r\n", inj_id, (unsigned long)new_volume);
                            config_changed = 1;
                        }
                    }
                    else
                    {
                        LOG_NET("TCP invalid volume inj%u, volume:%lu\r\n", inj_id, (unsigned long)new_volume);
                    }
                }
                else
                {
                   LOG_NET("TCP modify volume invalid inj_id:%u\r\n", inj_id);
                }
            }

            // 配置有变更时，统一保存到Flash并同步生效
            if(config_changed)
            {
                save_injector_config(&injector_config);
                sync_config_file();
                sync_injector_timers();
            }

            // 出油口ID合法性校验：recv_item.inj_id 来自主机下发，未校验会越界写入
            // task_object_list[3].inject_id，进而使后续 main_sys_status.injector[inject_id-1]
            // 无界读取（0→-1 / 200→199）。此处先行拦截，非法ID直接丢弃并上报失败。
            if(recv_item.inj_id >= 1 && recv_item.inj_id <= injector_count)
            {
            uint8_t idx = 3;//固定写入3号任务槽
            //if(task_object_list[idx].task_status != 1)
            if(task_object_list[idx].task_status == 0)
            {
                LOG_NET("task_object_list[3].task_status %d\r\n",task_object_list[idx].task_status);
                task_object_list[idx].inject_id   = recv_item.inj_id;
                task_object_list[idx].val         = recv_item.inj_v;
                task_object_list[idx].task_status = 1;
                LOG_NET("TCP task write slot3 ok: inj= %u; vol= %lu; inj_ts= %lu; task_id= %s\r\n",
                    recv_item.inj_id, (unsigned long)recv_item.inj_v, (unsigned long)recv_item.inj_ts, recv_item.task_id);
                // 仅任务成功落地时，更新全局任务ID
                memset(&g_tcp_task_bind, 0, sizeof(g_tcp_task_bind));
                strncpy(g_tcp_task_bind.task_id, recv_item.task_id, sizeof(g_tcp_task_bind.task_id) - 1);
                g_tcp_task_bind.task_id[sizeof(g_tcp_task_bind.task_id) - 1] = '\0';
                g_tcp_task_bind.bind_inj_id = recv_item.inj_id;
            }
            else
            {
                // 槽位繁忙、任务丢弃，不更新 g_task_id
                LOG_NET("slot3 busy,discard tcp task: inj= %u; vol= %lu; inj_ts= %lu; task_id= %s\r\n",
                    recv_item.inj_id, (unsigned long)recv_item.inj_v, (unsigned long)recv_item.inj_ts, recv_item.task_id);
//-------------------------------失败上报------------------------------------------------------------------------------------------------    
                tcp_report_fail(recv_item.task_id, recv_item.inj_id, 10, "The task slot3 is busy !");
//-------------------------------------------------------------------------------------------------------------------------------
            }
            }
            else
            {
                LOG_NET("TCP task inj_id %u out of range, discard\r\n", recv_item.inj_id);
                tcp_report_fail(recv_item.task_id, recv_item.inj_id, 11, "Invalid injector id !");
            }
        }
    }
}


/**
 * @brief 周期 NTP 对时与 RTC 偏差校正，并采集 SHT40 温湿度缓存
 * @param arg FreeRTOS 线程参数（未使用）
 */
void TimeSyncTask(void *arg)
{
    char ntp_time_buf[32] = {0};
    char rtc_time_buf[32] = {0};
    char diff_buf[24] = {0};
    char ts_str[21]  = {0};
    char ts_buf[24] = {0};
    char ntp_ip_buf[20] = "";

    const uint64_t TIME_DIFF_THRESHOLD = 2000;  // 偏差阈值 2秒
    const uint32_t CHECK_INTERVAL      = 10000;  // 校验周期 10秒
    static uint32_t last_check_tick    = 0;
    static uint8_t  first_sync_done    = 0;     // 上电首次同步标记
    uint64_t rtc_ms = 0;
    uint64_t diff = 0;
    // 温湿度局部变量
    double temp_raw, hum_raw;
    for(;;)
    {
        uint32_t now_tick = HAL_GetTick();
        if(now_tick - last_check_tick >= CHECK_INTERVAL)
        {
            // ====================== 新增：定时采集SHT40温湿度 ======================
            SHT40_Read_Temperature_Humidity(&temp_raw, &hum_raw);
            if(temp_raw >= -40.0 && temp_raw <= 125.0 && hum_raw >= 0.0 && hum_raw <= 100.0)
            {
                int32_t temp_x10 = (int32_t)(temp_raw * 10.0);
                int32_t hum_x10  = (int32_t)(hum_raw  * 10.0);

                temp_x10 = temp_x10 < 0 ? 0 : temp_x10;
                temp_x10 = temp_x10 > 2000 ? 2000 : temp_x10;
                hum_x10  = hum_x10  < 0 ? 0 : hum_x10;
                hum_x10  = hum_x10  > 1000 ? 1000 : hum_x10;

                g_sht40_temp_cache = (uint16_t)temp_x10;
                g_sht40_hum_cache  = (uint16_t)hum_x10;
            }
            // 读取失败：直接保留上一次缓存值，不做任何修改
            // ======================================================================
            sys_unix_ms = 0;
            NTP_Force_Refresh();//主动刷新一次NTP时间，获取最新的时间戳用于打印（不依赖被动同步回调）
            osDelay(1000);//NTP发包收包需要一小段等待，不能立刻打印
            if(sys_unix_ms > 0)
            {
                rtc_ms = RTC_To_UnixMs();
                if(sys_unix_ms > rtc_ms)
                {
                    diff = sys_unix_ms - rtc_ms;
                }
                else
                {
                    diff = rtc_ms - sys_unix_ms;
                }

                // 上电首次 或 差值超限 执行同步
                if(first_sync_done == 0 || diff > TIME_DIFF_THRESHOLD)
                {
                    UnixMs_To_RTC(sys_unix_ms);

                    if(first_sync_done == 0)
                    {
                        first_sync_done = 1;
                        LOG_NET("Power-on first sync NTP -> RTC OK");
                    }
                    else
                    {
                        uint64_to_str_2(diff, diff_buf, sizeof(diff_buf));
                        LOG_NET("Time diff: %s ms > threshold, re-sync", diff_buf);
                    }
                }
            }
            // 格式化NTP服务端IP字符串
            const ip_addr_t *p_current_ntp = sntp_getserver(0);
            snprintf(ntp_ip_buf, sizeof(ntp_ip_buf), "%d.%d.%d.%d",
                    ip4_addr1(p_current_ntp),
                    ip4_addr2(p_current_ntp),
                    ip4_addr3(p_current_ntp),
                    ip4_addr4(p_current_ntp));
            LOG_NET("Current NTP Server IP: %s", ntp_ip_buf);
            // 打印NTP时间戳和RTC时间戳，观察两者是否一致（误差在TIME_DIFF_THRESHOLD毫秒内，符合预期）
            if(sys_unix_ms > 0)
            {
                stamp_to_time(sys_unix_ms, ntp_time_buf, sizeof(ntp_time_buf));
                uint64_to_str_2(sys_unix_ms, ts_str, sizeof(ts_str));
                LOG_NET("NTPTime: %s | MS_TS: %s", ntp_time_buf, ts_str);
            }
            else
            {
                LOG_NET("NTP sync fail, ts=0");
            }
            //RTC时间打印，观察是否与NTP时间一致
            rtc_ms = RTC_To_UnixMs();
            stamp_to_time(rtc_ms, rtc_time_buf, sizeof(rtc_time_buf));
            uint64_to_str_2(rtc_ms, ts_buf, sizeof(ts_buf));
            LOG_NET("RTCTime: %s | MS_TS: %s\r\n", rtc_time_buf, ts_buf);
            last_check_tick = now_tick;
        }
        osDelay(100); // 小延时，让出CPU
    }
}


/**
 * @brief 消费重启命令队列：忙碌则拒绝，否则存标记后复位重启
 * @param pvParameters FreeRTOS 线程参数（未使用）
 */
void vRebootTask(void *pvParameters)
{
    RebootCmd_t cmd;
    for(;;)
    {
        // 阻塞等待重启指令
        if(xQueueReceive(xRebootCmdQueue, &cmd, portMAX_DELAY) != pdPASS)
        {
            continue;
        }

        // 1. 读取设备忙碌状态，临界区保护防止内存撕裂
        uint8_t dev_busy;
        taskENTER_CRITICAL();
        dev_busy = main_sys_status.is_Busy;
        taskEXIT_CRITICAL();

        if(dev_busy == 1)
        {
            // 设备正在注油，拒绝本次重启，回复上位机
            tcp_send_device_reboot_ack(2, "device_busy, will reboot after injector task finish", 0);
            LOG_NET("Reject reboot: device busy, will reboot after oil filling finish, reason:%s\r\n", cmd.reason);
            // 循环阻塞等待，直到注油全部完成
            while(1)
            {
                taskENTER_CRITICAL();
                dev_busy = main_sys_status.is_Busy;
                taskEXIT_CRITICAL();
                if(dev_busy == 0)
                    break;
                vTaskDelay(pdMS_TO_TICKS(100));
            }
        }

        // 设备已空闲，接受重启，发送应答告知上位机
        cmd.delay_sec = 0;//强制延迟0秒，立即重启
        tcp_send_device_reboot_ack(0, "reboot_accepted", Initialization_time + cmd.delay_sec);
        LOG_NET("Accept reboot: delay = %lus, reason = %s\r\n", cmd.delay_sec, cmd.reason);

        // 3. 等待应答报文发送完成
        vTaskDelay(pdMS_TO_TICKS(500));

        // 4. 延迟指定秒数
        if(cmd.delay_sec > 0)
        {
            vTaskDelay(pdMS_TO_TICKS(cmd.delay_sec * 1000));
        }

        // 5. 写入掉电存储，标记主动重启
        reboot_save_persistent_info(cmd.reason);

        vTaskDelay(pdMS_TO_TICKS(500));
        
        //Flash写完再次校验忙碌状态
        while(1)
        {
            taskENTER_CRITICAL();
            dev_busy = main_sys_status.is_Busy;
            taskEXIT_CRITICAL();
            if(dev_busy == 0)
                break;
            LOG_NET("After flash write, device busy again, re-wait");
            vTaskDelay(pdMS_TO_TICKS(100));
        }

        // 6. 关闭总中断，执行系统软复位
        __set_FAULTMASK(1);
        HAL_NVIC_SystemReset();
        while(1); // 兜底死循环
    }
}


/**
 * @brief 消费 tcp_send_queue 统一发 TCP 报文，含拥塞丢弃保护
 * @param arg FreeRTOS 线程参数（未使用）
 * send_buf 维持 2048 字节
 * 移除 tcp_output，依赖 LwIP 内部定时器发送
 * 增加严格的空指针和长度检查
 * 兼容C89标准，大数组定义在函数头部，消除size_t类型转换警告
 */
void tcp_sender_task(void *arg)
{
    (void)arg;
    tcp_send_msg_t msg;

    // C89标准：局部大数组定义在函数最开头，仅占用一次栈空间
    char send_buf[2048];

    const uint32_t MAX_DROP_CNT = 16U; // 单次最多丢弃16条，防止死循环
    const uint32_t QUEUE_ALERT_THRESHOLD = 20U; // 队列堆积20条提前限流

    while(1)
    {
        // 1. 阻塞等待队列消息
        if(xQueueReceive(tcp_send_queue, &msg, portMAX_DELAY) != pdPASS)
        {
            continue;
        }

        // 2. 基础空指针校验
        if(msg.data == NULL)
        {
            continue;
        }

        // ==================================================
        // 关键修复：报文预处理全部锁外执行，减少持锁时间
        // ==================================================
        size_t json_len_size = strlen(msg.data);
        if(json_len_size >= sizeof(send_buf))
        {
            LOG_NET("TCP msg too long (%u), drop\r\n", (unsigned int)json_len_size);
            vPortFree(msg.data);
            continue;
        }

        u16_t json_len = (u16_t)json_len_size;
        u16_t send_len = json_len + 1; // 额外存放换行符

        // 拷贝报文并追加换行符
        memcpy(send_buf, msg.data, json_len);
        send_buf[json_len] = '\n';

        // 队列堆积预警，锁外先清理一部分，减少锁内耗时
        uint32_t pending = uxQueueMessagesWaiting(tcp_send_queue);
        if(pending > QUEUE_ALERT_THRESHOLD)
        {
            tcp_send_msg_t drop_msg;
            uint32_t clear = 0;
            while((xQueueReceive(tcp_send_queue, &drop_msg, 0) == pdPASS) && clear < MAX_DROP_CNT)
            {
                if(drop_msg.data)
                {
                    vPortFree(drop_msg.data);
                }
                clear++;
            }
            LOG_NET("Queue overflow pre clear %lu pkt\r\n", clear);
        }

        // ==================================================
        // 临界区：只做状态校验、发送空间校验、写入、推送
        // ==================================================
        osMutexAcquire(tcp_send_mutex, osWaitForever);

        // TCP未连接，丢弃消息释放内存
        if(tcp_pcb == NULL || g_tcp_connected != 1)
        {
            LOG_NET("TCP offline, drop message\r\n");
            vPortFree(msg.data);
            osMutexRelease(tcp_send_mutex);
            continue;
        }

        // 校验lwIP发送缓冲区剩余空间
        u16_t free_buf = tcp_sndbuf(tcp_pcb);
        // 缓存不足，锁内最多清空MAX_DROP_CNT条，避免死循环
        uint32_t drop_cnt = 0;
        while((free_buf < send_len) && (drop_cnt < MAX_DROP_CNT))
        {
            tcp_send_msg_t drop_msg;
            if(xQueueReceive(tcp_send_queue, &drop_msg, 0) == pdPASS)
            {
                if(drop_msg.data != NULL)
                {
                    vPortFree(drop_msg.data);
                    LOG_NET("TCP buf full, drop pending pkt\r\n");
                }
                drop_cnt++;
            }
            else
            {
                break;
            }
            free_buf = tcp_sndbuf(tcp_pcb);
        }

        if(free_buf < send_len)
        {
            LOG_NET("TCP send buf full (need %d, free %d), drop pkt\r\n", send_len, free_buf);
            vPortFree(msg.data);
            osMutexRelease(tcp_send_mutex);
            continue;
        }

        // 3. 写入 lwIP 发送缓存
        err_t ret = tcp_write(tcp_pcb, send_buf, send_len, TCP_WRITE_FLAG_COPY);
        // 4. 关键恢复：强制推送报文到网络，否则数据可能卡在缓存里发不出去
        if(ret == ERR_OK) 
        {
            //tcp_output(tcp_pcb); 
            vPortFree(msg.data);
            osMutexRelease(tcp_send_mutex);
        }
        else 
        {
            LOG_NET("tcp_write fail, err:%d, mark async close\r\n", ret);
            tcp_pending_close = 1;
            // 失败提前释放、解锁、跳出循环，不再执行下方代码
            vPortFree(msg.data);
            osMutexRelease(tcp_send_mutex);
            continue;
        }
    }
}


//======================== 分次任务调度器（100ms 周期） =============================
// 分次批次：不论在线/离线，各批按自身 exec_at 到点执行【本批次 inj_v】（断连前已入表的批同样正常跑完本批）
// 离线整轮自主注油：由下方【离线轮次周期整批注油】单独承担（§6.9）
// 节拍 100ms：起动误差 = 调度检测(≤100ms) + injector_task 取任务(≤100ms) ≈ ≤0.2s（单次注油动作约 400ms）
/**
 * @brief 100ms 调度：type=3 批次到点执行 + 离线整轮周期注油
 * @param argument FreeRTOS 线程参数（未使用）
 */
void task_scheduler_task(void *argument)
{
    (void)argument;
    for(;;)
    {
        osDelay(100); // 100ms 节拍

        uint32_t now = (uint32_t)Get_Unix_Second();
        // 正常运行模式：业务离线判据只看真实 TCP 连接（模拟离线开关已停用）。
        uint8_t online = (g_tcp_connected == 1) ? 1 : 0;

        // ---- 分次批次调度：不论在线/离线，均按各自 exec_at 到点执行【本批次】(inj_v) ----
        // 断连前已入表的批次，即使到达 exec_at 时已离线，也只正常执行本批次、不做整轮集中注油；
        // 离线"一次性整轮注油"由下方【离线轮次周期整批注油】独立承担（§6.9），两条路径互不重叠。
        // 节拍 100ms：起动误差 = 调度检测(≤100ms) + injector_task 取任务(≤100ms) ≈ ≤0.2s（单次注油动作约 400ms）
        // 同拍只触发一个批次（槽3 单槽串行）：先从所有"已到点"的表项中选出 exec_at 最早者再触发，
        //   排序键 = exec_at；入表时 exec_at==0 的立即任务已被赋为入表时刻，故不再有键=0的项，
        //   全部按时间先后排序；exec_at 相同时按下标小者优先（严格小于比较，入表顺序稳定）。
        //   选完再判槽3：空闲则触发；忙则本拍整拍不触发、等下一拍重试（表项原样保留，不丢批不改状态）。
        int pick = -1;           // 本拍待触发的表项下标，-1 = 无到点批次
        uint32_t pick_at = 0;    // 选中项的排序键（exec_at，恒>0）
        for(uint8_t i = 0; i < SCHED_MAX; i++)
        {
            SplitTaskSched_t *s = &g_sched_list[i];
            if(s->valid == 0 || s->done == 1) continue;

            // 超时丢弃（所有批次统一，含入表时赋时的立即任务）：exec_at 到点后超过
            //   SPLIT_EXEC_TIMEOUT_SEC(10s) 仍未被触发（长期槽3忙/非READY/系统忙），说明该批已失时效
            //   -> 上报失败帧(错误码12)并回收槽位。不再按"超时当下状态"细分原因：当下状态只是瞬时值，
            //   不能代表这 10s 内一直未执行的原因；运行模式由 error_msg 的 running_mode 带出（忙闲状态不上报）。
            //   用 now>exec_at 后再做差，避免无符号回绕；在线上报、离线由发送守卫静默丢弃。
            if(s->exec_at > 0U && now > s->exec_at && (now - s->exec_at) > SPLIT_EXEC_TIMEOUT_SEC)
            {
                LOG_NET("split sub timeout drop: task_id=%s inj_id=%u inj_v=%lu sub=%u/%u exec_at=%lu now=%lu error_code=12\r\n",
                    s->task_id, s->inj_id, (unsigned long)s->inj_v, s->sub_index, s->sub_total,
                    (unsigned long)s->exec_at, (unsigned long)now);
                tcp_report_split_timeout(s);   // 须在清空表项前调用（需读 task_id/sub 索引）
                memset(s, 0, sizeof(SplitTaskSched_t)); // valid=0 done=0：回收槽位
                continue;
            }

            // 到点才执行（exec_at 恒>0：立即任务入表时已赋时为当前秒，故到点即本拍）
            if(s->exec_at > 0 && now < s->exec_at) continue;
            uint32_t key = s->exec_at;
            if(pick < 0 || key < pick_at) { pick = (int)i; pick_at = key; }
        }

        // 槽3 忙 -> 批次本拍不触发，等下一拍重试（表项原样保留，绝不在注油途中改写 val）
        // 模式/忙闲守卫与 TCP_task_processing_task 对齐：type=3 只在 SYS_MODE_READY 且系统空闲时执行。
        // 非 READY（MONITOR/SETTING/STARTING/AUTO）或系统忙 -> 表项原样保留，等条件恢复后按原 exec_at 补执行；
        //   若累计超过 SPLIT_EXEC_TIMEOUT_SEC(10s) 仍触发不了，则由上方扫描循环超时丢弃（错误码12）。
        // 立即任务(exec_at==0)入表时已赋当前秒、同样走此保留逻辑，不再有"当场丢弃"分支。
        // 也绝不在注油途中改写 val。
        if(pick >= 0 && task_object_list[3].task_status == 0 && inject_task_allowed())
        {
            SplitTaskSched_t *s = &g_sched_list[pick];

            // 触发单批次执行
            memset(&g_tcp_task_bind, 0, sizeof(g_tcp_task_bind));
            strncpy(g_tcp_task_bind.task_id, s->task_id, sizeof(g_tcp_task_bind.task_id) - 1);
            g_tcp_task_bind.task_id[sizeof(g_tcp_task_bind.task_id) - 1] = '\0';
            g_tcp_task_bind.bind_inj_id = s->inj_id;

            // 分次回报上下文：正常带上 sub_index/sub_total。
            // 离线时 execute_result 会被 g_tcp_connected 守卫丢弃（契约离线免回报）；
            // 若注油执行期间恰好重连，则该条回报带 sub 信息发出，对网关是正确的本批已执行语义。
            memset(&g_slot3_ctx, 0, sizeof(g_slot3_ctx));
            g_slot3_ctx.valid     = 1;
            strncpy(g_slot3_ctx.task_id, s->task_id, sizeof(g_slot3_ctx.task_id) - 1);
            g_slot3_ctx.task_id[sizeof(g_slot3_ctx.task_id) - 1] = '\0';
            g_slot3_ctx.inj_id    = s->inj_id;
            g_slot3_ctx.sub_index = s->sub_index;
            g_slot3_ctx.sub_total = s->sub_total;

            task_object_list[3].inject_id   = s->inj_id;
            task_object_list[3].val         = s->inj_v;   // 本批次注油量（mL）
            task_object_list[3].task_status = 1;

            s->done = 1; // 已下发，防止重复触发
            s->valid = 0; // 执行完毕即回收槽位：本表回归同时挂起份数上限语义（方案 A）
            LOG_NET("split sub triggered: task_id=%s inj_id=%u inj_v=%lu sub=%u/%u exec_at=%lu online=%d\r\n",
                s->task_id, s->inj_id, (unsigned long)s->inj_v, s->sub_index, s->sub_total,
                (unsigned long)s->exec_at, online);
        }

        // ---- 离线轮次周期整批注油（§6.9）：覆盖"整轮都发生在离线期（收不到任何批）"的后续轮次 ----
        // 与上方 g_sched_list 离线分支互补：上方覆盖"本轮已收批在离线态到达 exec_at"，此处覆盖"后续整轮自行注"。
        // 2026-10-30：原为单份全局配置，只能记 1 个注油点（其余点离线期不注油）；现按 inj_id-1 分槽（8 点各一份），
        //   每次触发选【到期最早】的槽（last_fire_unix + adj_period_sec 最小者；同值按下标小者优先，保持稳定）。
        // 仅离线触发（online==0）；槽3忙 / 非 READY 模式 / 系统忙 -> 本拍跳过、不推进 last_fire（下拍重试），
        //   绝不在注油过程中覆盖 val；total_x10==0 视为无效轮次跳过。
        // 离线发送被 g_tcp_connected 守卫丢弃，故不回报 execute_result（契约离线免回报）。
        if(!online && task_object_list[3].task_status == 0 && inject_task_allowed())
        {
            // 先选后触发：挑【到期最早】的槽（先到先注；同到期按下标小者优先）
            int pick_slot = -1;
            uint32_t pick_due = 0;
            for(uint8_t i = 0; i < OFFLINE_ROUND_SLOTS; i++)
            {
                OfflineRoundSched_t *r = &g_offline_round_sched[i];
                if(r->valid == 0 || r->adj_period_sec == 0 || r->total_x10 == 0) continue;
                uint32_t due = r->last_fire_unix + r->adj_period_sec;
                if(now < due) continue;                       // 未到期
                if(pick_slot < 0 || due < pick_due) { pick_slot = (int)i; pick_due = due; }
            }
            if(pick_slot >= 0)
            {
                OfflineRoundSched_t *r = &g_offline_round_sched[pick_slot];
                memset(&g_tcp_task_bind, 0, sizeof(g_tcp_task_bind));
                strncpy(g_tcp_task_bind.task_id, r->task_id, sizeof(g_tcp_task_bind.task_id) - 1);
                g_tcp_task_bind.task_id[sizeof(g_tcp_task_bind.task_id) - 1] = '\0';
                g_tcp_task_bind.bind_inj_id = r->inj_id;

                // 离线整轮一次性注油：保持 g_slot3_ctx.valid=0 不回显 sub；val=total_x10 整轮量
                memset(&g_slot3_ctx, 0, sizeof(g_slot3_ctx));
                task_object_list[3].inject_id   = r->inj_id;
                task_object_list[3].val         = r->total_x10;
                task_object_list[3].task_status = 1;

                r->last_fire_unix = now; // 推进【本槽】轮次参考，防同轮重注/爆发补注（绝不 += adj_period_sec）
                LOG_NET("offline periodic round inject: task_id=%s inj_id=%u total_x10=%lu\r\n",
                    r->task_id, r->inj_id, (unsigned long)r->total_x10);
            }
        }
    }
}


/**
 * @brief 【通讯测试模式】模拟注油任务：消费 task_object_list[3]，按真实协议回报 execute_result
 * @param arg FreeRTOS 线程参数（未使用）
 * @note 未接电机/传感器时替代 injector_task；线程创建见 freertos.c ETH_InitTask()，
 *       就绪态由 StartDefaultTask() 伪造。不调用任何电机/传感器驱动，
 *       不写 main_sys_status.injector[]（Modbus 寄存器映射），仅复用以太网侧回报链路。
 *       执行 / 回报 / 收尾顺序与真实链 injector_task -> inject_running 对齐。
 */
// 模拟单次 1mL 注油耗时（ms）；真实链约 400ms，可调小以加快通讯压测
#define TEST_INJ_ML_DELAY_MS   300
// 最后一帧进度(=1)与总结结果帧(=2/3)之间的间隔（ms）；tcp_sender_task 为 100ms 节拍，
// 留 200ms 可保证两帧分在不同发送节拍，避免连续两帧被合并为一个 TCP 段
#define TEST_INJ_RESULT_GAP_MS 200
void test_oil_filling_task(void *arg)
{
    const uint8_t slot_idx = 3;          // 以太网任务专用槽，与 TCP_task_processing_task / 调度器一致
    ExecuteResultInfo_t exec_info;       // 局部变量，避免与 tcp_report_fail 等并发踩踏
    uint16_t fill_total;                 // 本批注油次数（1mL/次）
    uint16_t fill_cur;                   // 已完成次数
    uint8_t  inj_id;
    uint32_t single_start_tick;
    uint32_t single_cost_ms;
    uint32_t total_cost_ms;
    uint8_t  fill_err_flag;
    uint16_t fill_err_code;
    char     fill_err_str[32];
    char     task_id[TASK_ID_LEN];
    uint16_t sub_index;
    uint16_t sub_total;

    for(;;)
    {
        if(task_object_list[slot_idx].task_status != 1U)
        {
            osDelay(50);   // 50ms 节拍，让出 CPU
            continue;
        }

        // 1) 快照本批参数：执行期间槽3仍为忙，但固定字段可防回报串台
        inj_id         = task_object_list[slot_idx].inject_id;
        fill_total     = task_object_list[slot_idx].val;
        fill_cur       = 0;
        single_cost_ms = 0;
        total_cost_ms  = 0;
        fill_err_flag  = 0;
        fill_err_code  = 0;
        memset(fill_err_str, 0, sizeof(fill_err_str));

        // task_id 绑定校验与 inline_report_result() 一致
        if(g_tcp_task_bind.bind_inj_id != 0 && g_tcp_task_bind.bind_inj_id == inj_id)
        {
            strncpy(task_id, g_tcp_task_bind.task_id, sizeof(task_id) - 1);
        }
        else
        {
            strncpy(task_id, "0", sizeof(task_id) - 1);
        }
        task_id[sizeof(task_id) - 1] = '\0';

        // 分次回报上下文（仅 type=3 在线批次有效，原样回显下行 sub_index/sub_total）
        if(g_slot3_ctx.valid && g_slot3_ctx.inj_id == inj_id)
        {
            sub_index = g_slot3_ctx.sub_index;
            sub_total = g_slot3_ctx.sub_total;
        }
        else
        {
            sub_index = 0;
            sub_total = 0;
        }

        main_sys_status.is_Busy = 1U;
        g_current_running_inj_id = inj_id;
        LOG_NET("[TEST] Start oil filling, inj_id:%u, total vol:%u mL, task_id:%s, sub:%u/%u\r\n",
                inj_id, fill_total, task_id, sub_index, sub_total);

        // 2) 公共字段只组装一次，进度帧 / 结果帧仅改状态、进度与耗时
        memset(&exec_info, 0, sizeof(exec_info));
        strncpy(exec_info.task_id, task_id, sizeof(exec_info.task_id) - 1);
        exec_info.task_id[sizeof(exec_info.task_id) - 1] = '\0';
        exec_info.inj_id      = inj_id;
        exec_info.sub_index   = sub_index;
        exec_info.sub_total   = sub_total;
        exec_info.valve_temp  = g_sht40_temp_cache;
        exec_info.valve_hum   = g_sht40_hum_cache;

        // 3) 逐 mL 模拟：每完成 1 次动作上报一次 execute_result=1（与 inject_running 一致）
        for(uint16_t i = 1; i <= fill_total; i++)
        {
            if(g_force_stop_task == 1)
            {
                fill_err_flag = 1;
                fill_err_code = 3003;   // 协议 V2.8 §11.2 TaskInterrupted
                strncpy(fill_err_str, "TaskInterrupted", sizeof(fill_err_str) - 1);
                fill_err_str[sizeof(fill_err_str) - 1] = '\0';
                LOG_NET("[TEST] Remote stop_task triggered, break filling loop\r\n");
                break;
            }
            single_start_tick = HAL_GetTick();
            osDelay(pdMS_TO_TICKS(TEST_INJ_ML_DELAY_MS));
            single_cost_ms = HAL_GetTick() - single_start_tick;
            total_cost_ms += single_cost_ms;
            fill_cur       = i;

            exec_info.actual_volume  = fill_cur;
            exec_info.execute_result = 1;          // 进行中
            exec_info.valve_act_tm   = single_cost_ms;
            exec_info.valve_total_tm = total_cost_ms;
            exec_info.error_code     = 0;
            strncpy(exec_info.error_msg, "OK", sizeof(exec_info.error_msg) - 1);
            exec_info.error_msg[sizeof(exec_info.error_msg) - 1] = '\0';

            tcp_send_execute_result(&exec_info, 1U);   // 未连网由 g_tcp_connected 守卫静默丢弃
            LOG_NET("[TEST] Filling progress: %u / %u mL\r\n", fill_cur, fill_total);
        }

        // 最后一帧进度(=1)与总结结果帧(=2/3)之间留一个间隔：
        // 让 tcp_sender_task 先把进度帧发出，避免两帧挤在同一发送节拍；
        // 该间隔不属于阀体动作，不计入 valve_act_tm / valve_total_tm。
        osDelay(pdMS_TO_TICKS(TEST_INJ_RESULT_GAP_MS));

        // 4) 结束帧：成功 2 / 失败 3（失败时组包函数按字典序追加 error_code、error_msg）
        exec_info.actual_volume  = fill_cur;
        exec_info.valve_act_tm   = (fill_cur > 0) ? (total_cost_ms / fill_cur) : 0;  // 单次平均耗时
        exec_info.valve_total_tm = total_cost_ms;
        if(fill_err_flag == 0)
        {
            exec_info.execute_result = 2;
            exec_info.error_code     = 0;
            strncpy(exec_info.error_msg, "Filling complete successfully", sizeof(exec_info.error_msg) - 1);
        }
        else
        {
            exec_info.execute_result = 3;
            exec_info.error_code     = fill_err_code;
            strncpy(exec_info.error_msg, fill_err_str, sizeof(exec_info.error_msg) - 1);
        }
        exec_info.error_msg[sizeof(exec_info.error_msg) - 1] = '\0';
        tcp_send_execute_result(&exec_info, 1U);

        // 5) 收尾顺序与真实链一致：先清分次上下文，再释放槽3，防调度器新批 ctx 被抹掉
        g_slot3_ctx.valid = 0;
        task_object_list[slot_idx].task_status = 0U;
        g_current_running_inj_id = 0;
        main_sys_status.is_Busy = 0U;
        memset(&g_tcp_task_bind, 0, sizeof(g_tcp_task_bind));
        g_force_stop_task = 0;
        memset(g_stop_target_task_id, 0, sizeof(g_stop_target_task_id));

        LOG_NET("[TEST] Oil filling %s, inj_id:%u, actual vol:%u mL, total time:%lu ms, err:%u\r\n",
                fill_err_flag ? "FAIL" : "done", inj_id, fill_cur,
                (unsigned long)total_cost_ms, fill_err_code);
    }
}


