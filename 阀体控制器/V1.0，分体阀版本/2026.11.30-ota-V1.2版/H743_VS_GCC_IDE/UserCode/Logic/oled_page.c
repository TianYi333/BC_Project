/**
 * @file oled_page.c
 * @brief OLED页面管理源文件
 * @author 梁伟
 * @date 2026-04-20
 */

#include "oled_page.h"
#include "cmsis_os2.h"
#include "FreeRTOS.h"
#include "msg_queue.h"
#include "oled_task.h"
#include "oled_u8g2.h"
#include "rtc_clock.h"
#include "project_config.h"   // DEVICE_FW_VER：关于设备页显示实际固件版本
#include "running_logic.h"
#include "sht40.h"
#include "task.h"
#include <Encoder.h>
#include <stdint.h>
#include <string.h>
#include <stdio.h>
#include "system_service.h"
#include "syncif.h"
#include "net_comm_task.h"   // 网络设置页：读写 g_net_cfg 并调用 net_config_save()

// 全局菜单实例
Menu g_menu;

Menu system_settings_menu;

// Serial Port 仅保留串口波特率编辑页 edit_baud_page()（定义在文件后部）

/* ============================ 中英文双语切换 ============================
 * 语言状态独立存 FlashDB key "oled_lang"，不进 main_config，因此不影响
 * Modbus 寄存器映射。菜单项只改 item_name 指针，不动 MenuItem 数组本身，
 * oled_task.c 里的 menu_init() 调用也保持不变。
 * ====================================================================== */
volatile uint8_t g_oled_lang = OLED_LANG_CN;

static char *const s_main_menu_names_cn[6] = {
    "主页", "系统设置", "注油测试", "单元测试", "关于设备", "重启"};
static char *const s_main_menu_names_en[6] = {
    "Home Page", "System Settings", "Test Running", "Unit Test", "About Device", "Reboot"};

static char *const s_sys_menu_names_cn[9] = {
    "串口设置", "网络设置", "P电机手动校准", "Q电机手动校准", "P电机转速", "Q电机转速", "恢复出厂", "语言", "返回"};
static char *const s_sys_menu_names_en[9] = {
    "Serial Port", "Network Setup", "P Model Init", "Q Model Init", "P Model Speed", "Q Model Speed", "Restore Factory", "Language", "Back"};

extern MenuItem system_settings_menu_items[9]; // 下方定义，此处需前向声明

static void oled_lang_apply_menu(void)
{
    char *const *names = (g_oled_lang == OLED_LANG_CN) ? s_main_menu_names_cn : s_main_menu_names_en;
    for (uint8_t i = 0U; i < 6U; i++)
    {
        g_menu_items[i].item_name = names[i];
    }
    names = (g_oled_lang == OLED_LANG_CN) ? s_sys_menu_names_cn : s_sys_menu_names_en;
    for (uint8_t i = 0U; i < 9U; i++)
    {
        system_settings_menu_items[i].item_name = names[i];
    }
}

void oled_lang_init(void)
{
    g_oled_lang = sysdb_get_u8("oled_lang", OLED_LANG_CN);
    if (g_oled_lang > OLED_LANG_EN)
    {
        g_oled_lang = OLED_LANG_CN;
    }
    oled_lang_apply_menu();
}

void oled_lang_toggle(void)
{
    /* 先算目标语言、写 FlashDB；仅当落盘成功才切换界面状态，
       避免写入失败时界面已变英文、掉电重启后又退回中文的不一致 */
    uint8_t new_lang = (g_oled_lang == OLED_LANG_CN) ? OLED_LANG_EN : OLED_LANG_CN;
    if (sysdb_set_u8("oled_lang", new_lang) == 0U)
    {
        show_oled_msg(OLED_MSG_ERROR, OLANG("语言保存失败", "Language save failed"));
        return;
    }
    g_oled_lang = new_lang;
    oled_lang_apply_menu();
}

/**
 * 系统设置 → 语言：短按切换中/英，保持当前光标，返回后由调用方重绘
 */
static void language_settings_callback(void)
{
    uint8_t cur = system_settings_menu.cur_index;
    uint8_t top = system_settings_menu.top_index;
    oled_lang_toggle();
    system_settings_menu.cur_index = cur;
    system_settings_menu.top_index = top;
}

/**
 * 系统设置次级菜单项（7→8 项，新增「语言/Language」）
 */
MenuItem system_settings_menu_items[] = {
    {"串口设置", serial_port_settings_callback},
    {"网络设置", network_settings_callback},
    {"P电机手动校准", p_model_init_callback},
    {"Q电机手动校准", q_model_init_callback},
    {"P电机转速", p_model_speed_settings_callback},
    {"Q电机转速", q_model_speed_settings_callback},
    {"恢复出厂", restore_factory_settings_callback},
    {"语言", language_settings_callback},
    {"返回", NULL}}; // 返回上一级菜单项，回调函数为NULL，特殊处理

// 定义菜单项
MenuItem g_menu_items[] = {
    {"主页", home_page_callback},
    {"系统设置", system_settings_callback},
    {"注油测试", test_running_callback},
    {"单元测试", menu_item_unit_test},
    {"关于设备", about_device_callback},
    {"重启", reboot_callback}};

/* ==================== 语言感知绘制（英文模式还原原厂字体） ====================
 * 中文：cn_font_* 点阵字库 + u8g2_DrawUTF8（中文必须走 UTF8 接口）
 * 英文：完全沿用汉化前的原厂字体与基线
 *       标题栏/品牌 = u8g2_font_ncenB14_tr，菜单项 = u8g2_font_9x15_tf，
 *       状态栏 = u8g2_font_6x10_tf（均取自汉化前版本 oled_page.c）
 * ======================================================================== */

/**
 * @brief 绘制品牌文字（主页标题栏 / 开机 LOGO 共用）
 * @param cn_base_y 中文基线
 * @param en_base_y 英文基线（沿用原厂）
 */
static void draw_brand_text(u8g2_t *u8g2, uint16_t cn_base_y, uint16_t en_base_y)
{
    if (g_oled_lang == OLED_LANG_CN)
    {
        u8g2_SetFont(u8g2, cn_font_16_bold);
        u8g2_DrawUTF8(u8g2, (OLED_WIDTH - u8g2_GetUTF8Width(u8g2, "博驰润滑科技")) / 2,
                      cn_base_y, "博驰润滑科技");
    }
    else
    {
        u8g2_SetFont(u8g2, u8g2_font_ncenB14_tr);
        u8g2_DrawStr(u8g2, (OLED_WIDTH - u8g2_GetStrWidth(u8g2, "BORCH  LUBE")) / 2,
                     en_base_y, "BORCH  LUBE");
    }
}

/**
 * @brief 绘制菜单标题栏文字（居中，反色由调用方设置）
 */
static void draw_menu_title(u8g2_t *u8g2, const char *title)
{
    if (g_oled_lang == OLED_LANG_CN)
    {
        u8g2_SetFont(u8g2, cn_font_16);
        u8g2_DrawUTF8(u8g2, (OLED_WIDTH - u8g2_GetUTF8Width(u8g2, title)) / 2, 19, title);
    }
    else
    {
        u8g2_SetFont(u8g2, u8g2_font_ncenB14_tr);
        u8g2_DrawStr(u8g2, (OLED_WIDTH - u8g2_GetStrWidth(u8g2, title)) / 2, 16, title);
    }
}

/**
 * @brief 绘制一行菜单项文字（居中；颜色由调用方设置）
 */
static void draw_menu_item_text(u8g2_t *u8g2, const char *text, uint16_t menu_y)
{
    if (g_oled_lang == OLED_LANG_CN)
    {
        u8g2_SetFont(u8g2, cn_font_16);
        u8g2_DrawUTF8(u8g2, (OLED_WIDTH - u8g2_GetUTF8Width(u8g2, text)) / 2, menu_y + 12, text);
    }
    else
    {
        u8g2_SetFont(u8g2, u8g2_font_9x15_tf);
        u8g2_DrawStr(u8g2, (OLED_WIDTH - u8g2_GetStrWidth(u8g2, text)) / 2, menu_y + 8, text);
    }
}

/**
 * @brief 绘制状态栏文字（居中，反色由调用方设置）
 */
static void draw_status_text(u8g2_t *u8g2, const char *text)
{
    if (g_oled_lang == OLED_LANG_CN)
    {
        u8g2_SetFont(u8g2, cn_font_12);
        u8g2_DrawUTF8(u8g2, (OLED_WIDTH - u8g2_GetUTF8Width(u8g2, text)) / 2, OLED_HEIGHT - 3, text);
    }
    else
    {
        u8g2_SetFont(u8g2, u8g2_font_6x10_tf);
        u8g2_DrawStr(u8g2, (OLED_WIDTH - u8g2_GetStrWidth(u8g2, text)) / 2, OLED_HEIGHT - 6, text);
    }
}

/**
 * @brief 按当前语言绘制文本：中文走点阵字库 + DrawUTF8，英文走原厂 ASCII 字体 + DrawStr
 * @param f_cn 中文点阵字体（cn_font_16 / cn_font_12 / cn_font_16_bold）
 * @param f_en 英文原厂字体（u8g2_font_ncenB14_tr / 9x15_tf / 10x20_tf / 6x10_tf / ncenB18_tr）
 */
static void draw_lang_text(u8g2_t *u8g2, const uint8_t *f_cn, const uint8_t *f_en,
                           const char *text, uint16_t x, uint16_t cn_y, uint16_t en_y)
{
    if (g_oled_lang == OLED_LANG_CN)
    {
        u8g2_SetFont(u8g2, f_cn);
        u8g2_DrawUTF8(u8g2, x, cn_y, text);
    }
    else
    {
        u8g2_SetFont(u8g2, f_en);
        u8g2_DrawStr(u8g2, x, en_y, text);
    }
}

/**
 * @brief 按当前语言测量文本宽度（字体对须与 draw_lang_text 一致）
 */
static uint16_t lang_text_width(u8g2_t *u8g2, const uint8_t *f_cn, const uint8_t *f_en,
                                const char *text)
{
    if (g_oled_lang == OLED_LANG_CN)
    {
        u8g2_SetFont(u8g2, f_cn);
        return (uint16_t)u8g2_GetUTF8Width(u8g2, text);
    }
    u8g2_SetFont(u8g2, f_en);
    return (uint16_t)u8g2_GetStrWidth(u8g2, text);
}

/**
 * @brief 显示温湿度页面
 */
void show_temperature_humidity_page(u8g2_t *u8g2)
{

    u8g2_FirstPage(u8g2);
    do
    {
        // 绘制标题栏
        u8g2_DrawBox(u8g2, 0, 0, OLED_WIDTH, 22);
        u8g2_SetDrawColor(u8g2, 0);
        draw_brand_text(u8g2, 19, 18);   // 中文基线19（cn_font_16_bold）/ 英文基线18（原厂 ncenB14_tr）

        if (main_sys_status.p_model.status != MOTOR_STATUS_READY)
        {
            u8g2_SetDrawColor(u8g2, 1);
            u8g2_DrawDisc(u8g2, 12, 32, 9, U8G2_DRAW_ALL);
            u8g2_SetFont(u8g2, u8g2_font_ncenB12_tr);
            u8g2_SetDrawColor(u8g2, 0);
            u8g2_DrawStr(u8g2, 7, 39, "P");
        }
        if (main_sys_status.q_model.motor_status != MOTOR_STATUS_READY)
        {
            u8g2_SetDrawColor(u8g2, 1);
            u8g2_DrawDisc(u8g2, 32, 32, 9, U8G2_DRAW_ALL);
            u8g2_SetFont(u8g2, u8g2_font_ncenB12_tr);
            u8g2_SetDrawColor(u8g2, 0);
            u8g2_DrawStr(u8g2, 27, 39, "Q");
        }

        if (main_sys_status.q_model.sen_status != SENSOR_STATUS_READY)
        {
            u8g2_SetDrawColor(u8g2, 1);
            u8g2_DrawDisc(u8g2, 52, 32, 9, U8G2_DRAW_ALL);
            u8g2_SetFont(u8g2, u8g2_font_ncenB12_tr);
            u8g2_SetDrawColor(u8g2, 0);
            u8g2_DrawStr(u8g2, 47, 39, "S");
        }

        // ==========同一行右侧显示设备ID ==========
        u8g2_SetDrawColor(u8g2, 1);
        u8g2_SetFont(u8g2, u8g2_font_9x15_tf);
        char sn_buf[32] = {0};
        snprintf(sn_buf, sizeof(sn_buf), "ID:%s", g_device_sn);
        // 靠右显示，距离屏幕右边缘10像素，Y基线和P/Q/S保持39
        uint16_t sn_width = u8g2_GetStrWidth(u8g2, sn_buf);
        uint16_t sn_x = OLED_WIDTH - sn_width - 10;
        u8g2_DrawStr(u8g2, sn_x, 39, sn_buf);
        // ==============================================

        u8g2_SetDrawColor(u8g2, 1);
        u8g2_SetFont(u8g2, u8g2_font_9x15_tf);
        SHT40_Read_Temperature_Humidity(&Temperature, &Humidity);
        char buf[32] = {0};
        float2str(Temperature, 2, buf, 32);

        // 温度/湿度：中文标签放大+数值分开；英文整行沿用原厂 "T: 25.30C" / "H: 55.20%"
        if (g_oled_lang == OLED_LANG_CN)
        {
            uint16_t t_lw = lang_text_width(u8g2, cn_font_16, u8g2_font_9x15_tf, "温度:");
            uint16_t h_lw = lang_text_width(u8g2, cn_font_16, u8g2_font_9x15_tf, "湿度:");
            draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, "温度:", 20, 103, 100);   // 下移3px：与9x15数值视觉中线对齐
            draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, "湿度:", 148, 103, 100);
            u8g2_SetFont(u8g2, u8g2_font_9x15_tf);   // 数值用 ASCII 字体
            u8g2_printf(u8g2, 20 + t_lw + 4, 100, "%sC", buf);
            memset(buf, 0, sizeof(buf));
            float2str(Humidity, 2, buf, 32);
            u8g2_printf(u8g2, 148 + h_lw + 4, 100, "%s%%", buf);
        }
        else
        {
            // 英文严格照原厂：整行格式，x=20 / 148，基线 y=100
            u8g2_SetFont(u8g2, u8g2_font_9x15_tf);
            u8g2_printf(u8g2, 20, 100, "T: %sC", buf);
            memset(buf, 0, sizeof(buf));
            float2str(Humidity, 2, buf, 32);
            u8g2_printf(u8g2, 148, 100, "H: %s%s", buf, "%");
        }
        refresh_rtc_time();
        u8g2_SetFont(u8g2, u8g2_font_9x15_tf);   // 日期行恢复 ASCII 字体
        
        u8g2_printf(u8g2, 40, 80, "20%02d-%02d-%02d %02d:%02d:%02d", RtcData.Year, RtcData.Month, RtcData.Date, RtcTime.Hours, RtcTime.Minutes, RtcTime.Seconds);
        // 状态栏
        u8g2_DrawBox(u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);
        u8g2_SetDrawColor(u8g2, 0);
        if (oled_msg.type != OLED_MSG_NULL)
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data)) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        else
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"))) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"), st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }

        u8g2_SetDrawColor(u8g2, 1);

    } while (u8g2_NextPage(u8g2));
}

/**
 * @brief 示例菜单项回调函数
 */
void home_page_callback(void)
{
    // 显示温湿度页面
    extern u8g2_t g_u8g2;
    show_temperature_humidity_page(&g_u8g2);

    // 等待长按返回
    EncoderState encoder_state;
    uint32_t start_time = xTaskGetTickCount();
    uint8_t long_pressed = 0;

    while (!long_pressed)
    {
        vTaskDelay(1);
        if (xQueueReceive(QUEUE_KEY, &encoder_state, pdMS_TO_TICKS(100)) == pdPASS)
        {
            if (encoder_state == ENCODER_PUTH_LONG)
            {
                long_pressed = 1;
            }
        }

        // 定期更新数据
        if (xTaskGetTickCount() - start_time > 500)
        {
            start_time = xTaskGetTickCount();
            show_temperature_humidity_page(&g_u8g2);
        }
    }
}

void system_settings_callback(void)
{

    menu_init(&system_settings_menu, system_settings_menu_items, sizeof(system_settings_menu_items) / sizeof(MenuItem));

    EncoderState encoder_state;
    // 显示菜单页面
    show_oled_system_settings_menu_page(&g_u8g2);
    uint8_t in_system_settings = 1;

    while (in_system_settings)
    {
        // 检查是否有编码器事件
        if (xQueueReceive(QUEUE_KEY, &encoder_state, portMAX_DELAY))
        {
            // 处理编码器事件
            switch (encoder_state)
            {
            case ENCODER_CW: // 顺时针旋转 - 向下导航
                system_settings_menu_handle_event(MENU_EVENT_DOWN, &in_system_settings);
                show_oled_system_settings_menu_page(&g_u8g2);
                break;
            case ENCODER_CCW: // 逆时针旋转 - 向上导航
                system_settings_menu_handle_event(MENU_EVENT_UP, &in_system_settings);
                show_oled_system_settings_menu_page(&g_u8g2);
                break;
            case ENCODER_PUTH: // 短按按钮 - 确认选择
                system_settings_menu_handle_event(MENU_EVENT_ENTER, &in_system_settings);
                // 子页面返回后重绘本级菜单（原实现缺此步，会停留在子页面画面）
                if (in_system_settings)
                {
                    show_oled_system_settings_menu_page(&g_u8g2);
                }
                break;
            case ENCODER_PUTH_LONG: // 长按按钮 - 返回操作
                system_settings_menu_handle_event(MENU_EVENT_BACK, &in_system_settings);
                in_system_settings = 0;
                show_oled_system_settings_menu_page(&g_u8g2);
                break;
            default:
                break;
            }
        }
    }
}

/**
 * @brief 显示P模型初始化页面
 * @param u8g2 用于绘制的u8g2实例指针
 * @param angle 当前角度值
 * @param msg 状态消息字符串
 */
void show_p_model_init_page(u8g2_t *u8g2, uint16_t angle, char *msg)
{
    u8g2_FirstPage(u8g2);
    do
    {
        // 绘制标题栏
        u8g2_DrawBox(u8g2, 0, 0, OLED_WIDTH, 22);
        u8g2_SetDrawColor(u8g2, 0);
        uint16_t title_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("P电机手动校准", "P Model Init"))) / 2;
        draw_lang_text(u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("P电机手动校准", "P Model Init"), title_x, 19, 16);
        u8g2_SetDrawColor(u8g2, 1);

        // 绘制P模型状态

        /* 绘制中心圆圈 */
        u8g2_DrawCircle(u8g2, OLED_WIDTH / 4, OLED_HEIGHT / 2, 30, U8G2_DRAW_ALL);

        /* 绘制旋转的线段 */
        float rad = (float)angle * 3.14159 / 180;
        int x = OLED_WIDTH / 4 + (int)(35 * cos(rad));
        int y = OLED_HEIGHT / 2 + (int)(35 * sin(rad));
        u8g2_DrawLine(u8g2, OLED_WIDTH / 4, OLED_HEIGHT / 2, x, y);
        /* 绘制P模型状态文本 */
        char ang_buf[32] = {0};
        snprintf(ang_buf, sizeof(ang_buf), OLANG("角度: %d", "Angle: %d"), angle);
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, ang_buf, 128, 48, 48);
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, msg, 128, 80, 80);

        // 状态栏
        u8g2_DrawBox(u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);
        u8g2_SetDrawColor(u8g2, 0);
        if (oled_msg.type != OLED_MSG_NULL)
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data)) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        else
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"))) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"), st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }

        u8g2_SetDrawColor(u8g2, 1);

    } while (u8g2_NextPage(u8g2));
}

void p_model_init_callback(void)
{
    // 停止系统运行，进入设置模式
    main_sys_status.running_mode = SYS_MODE_SETTING;
    uint16_t angle = 1;
    // P模型初始化页面
    extern u8g2_t g_u8g2;
    show_p_model_init_page(&g_u8g2, angle, OLANG("初始化中", "Init ..."));
    // 读取当前P电机角度
    angle = zdt_get_motor_loc_abs(P_MOTOR_ADDR, P_MOTOR_IF, zdt_p_msg, P_MOTOR_RATE);
    // 等待长按返回
    EncoderState encoder_state;
    uint8_t long_pressed = 0;

    while (!long_pressed)
    {
        if (xQueueReceive(QUEUE_KEY, &encoder_state, pdMS_TO_TICKS(100)) == pdPASS)
        {

            switch (encoder_state)
            {
            case ENCODER_PUTH_LONG:

                long_pressed = 1;
                // 返回前设置系统运行模式为SYS_MODE_STARTING
                main_sys_status.running_mode = SYS_MODE_STARTING;
                break;
            case ENCODER_PUTH:
                if (zdt_set_motor_reset_zero(P_MOTOR_ADDR, P_MOTOR_IF, zdt_p_msg) == 1)
                {
                    angle = zdt_get_motor_loc_abs(P_MOTOR_ADDR, P_MOTOR_IF, zdt_p_msg, P_MOTOR_RATE);
                    show_p_model_init_page(&g_u8g2, angle, OLANG("保存成功", "Save!"));
                }
                else
                {
                    show_p_model_init_page(&g_u8g2, angle, OLANG("失败", "Failed!"));
                }

                break;
            case ENCODER_CW:
                zdt_run_motor_loc_rel(P_MOTOR_ADDR, P_MOTOR_IF, zdt_p_msg, P_MOTOR_RATE, 0x01, MOTOR_RUN_CW);
                angle = zdt_get_motor_loc_abs(P_MOTOR_ADDR, P_MOTOR_IF, zdt_p_msg, P_MOTOR_RATE);
                show_p_model_init_page(&g_u8g2, angle, OLANG("就绪", "Ready!"));
                break;
            case ENCODER_CCW:
                zdt_run_motor_loc_rel(P_MOTOR_ADDR, P_MOTOR_IF, zdt_p_msg, P_MOTOR_RATE, 0x01, MOTOR_RUN_CCW);
                angle = zdt_get_motor_loc_abs(P_MOTOR_ADDR, P_MOTOR_IF, zdt_p_msg, P_MOTOR_RATE);
                show_p_model_init_page(&g_u8g2, angle, OLANG("就绪", "Ready!"));
                break;

            default:
                break;
            }
        }
    }
}

void show_q_model_init_page(u8g2_t *u8g2, uint16_t angle, char *msg)
{
    u8g2_FirstPage(u8g2);
    do
    {
        // 绘制标题栏
        u8g2_DrawBox(u8g2, 0, 0, OLED_WIDTH, 22);
        u8g2_SetDrawColor(u8g2, 0);
        uint16_t title_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("Q电机手动校准", "Q Model Init"))) / 2;
        draw_lang_text(u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("Q电机手动校准", "Q Model Init"), title_x, 19, 16);
        u8g2_SetDrawColor(u8g2, 1);

        // 绘制Q模型状态

        /* 绘制中心圆圈 */
        u8g2_DrawCircle(u8g2, OLED_WIDTH / 4, OLED_HEIGHT / 2, 30, U8G2_DRAW_ALL);

        /* 绘制旋转的线段 */
        float rad = (float)angle * 3.14159 / 180;
        int x = OLED_WIDTH / 4 + (int)(35 * cos(rad));
        int y = OLED_HEIGHT / 2 + (int)(35 * sin(rad));
        u8g2_DrawLine(u8g2, OLED_WIDTH / 4, OLED_HEIGHT / 2, x, y);
        /* 绘制P模型状态文本 */
        char ang_buf[32] = {0};
        snprintf(ang_buf, sizeof(ang_buf), OLANG("角度: %d", "Angle: %d"), angle);
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, ang_buf, 128, 48, 48);
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, msg, 128, 80, 80);

        // 状态栏
        u8g2_DrawBox(u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);
        u8g2_SetDrawColor(u8g2, 0);
        if (oled_msg.type != OLED_MSG_NULL)
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data)) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        else
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"))) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"), st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }

        u8g2_SetDrawColor(u8g2, 1);

    } while (u8g2_NextPage(u8g2));
}

void q_model_init_callback(void)
{
    uint16_t angle = 1;
    // 停止系统运行，进入设置模式
    main_sys_status.running_mode = SYS_MODE_SETTING;

    // Q模型初始化页面
    extern u8g2_t g_u8g2;

    show_q_model_init_page(&g_u8g2, angle, OLANG("初始化中", "Init ..."));
    // 读取当前Q电机角度
    angle = zdt_get_motor_loc_abs(Q_MOTOR_ADDR, Q_MOTOR_IF, zdt_q_msg, Q_MOTOR_RATE);

    // 等待长按返回
    EncoderState encoder_state;
    uint8_t long_pressed = 0;

    while (!long_pressed)
    {
        if (xQueueReceive(QUEUE_KEY, &encoder_state, pdMS_TO_TICKS(100)) == pdPASS)
        {

            switch (encoder_state)
            {
            case ENCODER_PUTH_LONG:
                long_pressed = 1;
                // 返回前设置系统运行模式为SYS_MODE_STARTING
                main_sys_status.running_mode = SYS_MODE_STARTING;
                break;
            case ENCODER_PUTH:
                if (zdt_set_motor_reset_zero(Q_MOTOR_ADDR, Q_MOTOR_IF, zdt_q_msg) == 1)
                {
                    angle = zdt_get_motor_loc_abs(Q_MOTOR_ADDR, Q_MOTOR_IF, zdt_q_msg, Q_MOTOR_RATE);
                    show_q_model_init_page(&g_u8g2, angle, OLANG("保存成功", "Save!"));
                }
                else
                {
                    show_q_model_init_page(&g_u8g2, angle, OLANG("失败", "Failed!"));
                }
                break;
            case ENCODER_CW:
                zdt_run_motor_loc_rel(Q_MOTOR_ADDR, Q_MOTOR_IF, zdt_q_msg, Q_MOTOR_RATE, 0x01, MOTOR_RUN_CW);
                angle = zdt_get_motor_loc_abs(Q_MOTOR_ADDR, Q_MOTOR_IF, zdt_q_msg, Q_MOTOR_RATE);
                show_q_model_init_page(&g_u8g2, angle, OLANG("就绪", "Ready!"));
                break;
            case ENCODER_CCW:
                zdt_run_motor_loc_rel(Q_MOTOR_ADDR, Q_MOTOR_IF, zdt_q_msg, Q_MOTOR_RATE, 0x01, MOTOR_RUN_CCW);
                angle = zdt_get_motor_loc_abs(Q_MOTOR_ADDR, Q_MOTOR_IF, zdt_q_msg, Q_MOTOR_RATE);
                show_q_model_init_page(&g_u8g2, angle, OLANG("就绪", "Ready!"));
                show_q_model_init_page(&g_u8g2, angle, OLANG("就绪", "Ready!"));
                break;

            default:
                break;
            }
        }
    }
}

void show_test_running_page(u8g2_t *u8g2, char *inj_num, char *msg)
{
    u8g2_FirstPage(u8g2);
    do
    {
        // 绘制标题栏
        u8g2_DrawBox(u8g2, 0, 0, OLED_WIDTH, 22);
        u8g2_SetDrawColor(u8g2, 0);
        uint16_t title_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("注油测试", "Test Running"))) / 2;
        draw_lang_text(u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("注油测试", "Test Running"), title_x, 19, 16);
        u8g2_SetDrawColor(u8g2, 1);

        // 绘制Q模型状态

        /* 绘制中心圆圈 */

        /* 绘制P模型状态文本 */
        char inj_buf[32] = {0};
        snprintf(inj_buf, sizeof(inj_buf), OLANG("注油口: %s", "injector: %s"), inj_num);
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, inj_buf, 40, 48, 48);
        snprintf(inj_buf, sizeof(inj_buf), OLANG("状态: %s", "status: %s"), msg);
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, inj_buf, 40, 80, 80);

        // 状态栏
        u8g2_DrawBox(u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);
        u8g2_SetDrawColor(u8g2, 0);
        if (oled_msg.type != OLED_MSG_NULL)
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data)) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        else
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"))) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"), st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }

        u8g2_SetDrawColor(u8g2, 1);

    } while (u8g2_NextPage(u8g2));
}

void test_running_callback(void)
{
    // 执行标记
    uint8_t running_tag = 0;
    uint8_t injector_num = 0;
    uint8_t inj_buf = 1;
    char running_msg[32] = {0};
    // 检查当前阀体状态，是否具备运行条件
    if (main_sys_status.running_mode == SYS_MODE_READY)
    {
        memset(running_msg, '\0', sizeof(running_msg));
        strncpy(running_msg, OLANG("就绪", "Ready!"), sizeof(running_msg) - 1);
        main_sys_status.running_mode = SYS_MODE_MONITOR;
        main_sys_status.is_Busy = 0;
    }
    else
    {
        memset(running_msg, '\0', sizeof(running_msg));
        strncpy(running_msg, OLANG("未就绪", "Not Ready !"), sizeof(running_msg) - 1);
    }
    // 测试运行页面
    extern u8g2_t g_u8g2;

    EncoderState encoder_state;
    uint8_t long_pressed = 0;

    while (!long_pressed)
    {
        if (xQueueReceive(QUEUE_KEY, &encoder_state, pdMS_TO_TICKS(100)) == pdPASS)
        {

            switch (encoder_state)
            {
            case ENCODER_PUTH_LONG:
                long_pressed = 1;
                // 返回前设置系统运行模式为SYS_MODE_STARTING
                main_sys_status.running_mode = SYS_MODE_STARTING;
                break;
            case ENCODER_PUTH:
                if (running_tag > 0)
                {
                    running_tag = 0;
                    memset(running_msg, '\0', sizeof(running_msg));
                    strncpy(running_msg, OLANG("已停止", "Stopped !"), sizeof(running_msg) - 1);
                }
                else
                {
                    running_tag = 1;

                    if (main_sys_status.running_mode == SYS_MODE_MONITOR)
                    {

                        running_tag = 1;
                        memset(running_msg, '\0', sizeof(running_msg));
                        strncpy(running_msg, OLANG("运行中", "Running !"), sizeof(running_msg) - 1);
                        // 任务列表中没有任务的时候再添加任务
                        if (main_sys_status.is_Busy == 0 && task_object_list[4].task_status == 0 && running_tag == 1)
                        {
                            if (injector_num == 0)
                            {
                                if (inj_buf > injector_count)
                                {
                                    inj_buf = 1;
                                    task_object_list[4].inject_id = inj_buf;
                                    task_object_list[4].task_status = 1;
                                    task_object_list[4].val = 3;
                                    inj_buf++;
                                }
                                else
                                {
                                    task_object_list[4].inject_id = inj_buf;
                                    task_object_list[4].task_status = 1;
                                    task_object_list[4].val = 3;
                                    inj_buf++;
                                }
                            }
                            else
                            {
                                task_object_list[4].inject_id = injector_num;
                                task_object_list[4].task_status = 1;
                                task_object_list[4].val = 3;
                            }
                        }
                    }
                    else
                    {
                        memset(running_msg, '\0', sizeof(running_msg));
                        strncpy(running_msg, OLANG("未就绪", "Not Ready !"), sizeof(running_msg) - 1);
                    }
                }

                break;
            case ENCODER_CW:
                if (injector_num > 7)
                {
                    injector_num = 0;
                }
                else
                {
                    injector_num++;
                }
                break;
            case ENCODER_CCW:
                if (injector_num < 1)
                {
                    injector_num = 8;
                }
                else
                {
                    injector_num--;
                }
                break;

            default:

                break;
            }
        }
        if (main_sys_status.running_mode == SYS_MODE_MONITOR && main_sys_status.is_Busy == 0 && task_object_list[4].task_status == 0 && running_tag == 1)
        {
            if (injector_num == 0)
            {
                if (inj_buf > injector_count)
                {
                    inj_buf = 1;
                    task_object_list[4].inject_id = inj_buf;
                    task_object_list[4].task_status = 1;
                    task_object_list[4].val = 3;
                    inj_buf++;
                }
                else
                {
                    task_object_list[4].inject_id = inj_buf;
                    task_object_list[4].task_status = 1;
                    task_object_list[4].val = 3;
                    inj_buf++;
                }
            }
            else
            {
                task_object_list[4].inject_id = injector_num;
                task_object_list[4].task_status = 1;
                task_object_list[4].val = 3;
            }
        }
        if (main_sys_status.running_mode == SYS_MODE_READY)
        {
            main_sys_status.running_mode = SYS_MODE_MONITOR;
            memset(running_msg, '\0', sizeof(running_msg));
            strncpy(running_msg, OLANG("就绪", "Ready!"), sizeof(running_msg) - 1);
        }
        show_test_running_page(&g_u8g2, injector_num == 0 ? OLANG("自动", "auto") : (char[2]){(char)(injector_num + '0'), '\0'}, running_msg);
    }
}

void about_device_callback(void)
{
    // 关于设备页面
    extern u8g2_t g_u8g2;

    u8g2_FirstPage(&g_u8g2);
    do
    {
        u8g2_DrawBox(&g_u8g2, 0, 0, OLED_WIDTH, 24);
        u8g2_SetDrawColor(&g_u8g2, 0);
        uint16_t title_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("关于设备", "About Device"))) / 2;
        draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("关于设备", "About Device"), title_x, 20, 16);
        u8g2_SetDrawColor(&g_u8g2, 1);

        draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_9x15_tf, OLANG("设备: BORCH LUBE", "Device: BORCH LUBE"), 50, 50, 50);
        char ver_buf[40] = {0};
        snprintf(ver_buf, sizeof(ver_buf), OLANG("版本: %s", "Version: %s"), DEVICE_FW_VER);
        draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_9x15_tf, ver_buf, 50, 70, 70);
        // 获取并显示芯片唯一序列号（UID 为十六进制数字，保留 ASCII 字体）
        STM32_UIDTypeDef uid;
        STM32_GetUID(&uid);
        u8g2_SetFont(&g_u8g2, u8g2_font_9x15_tf);
        u8g2_printf(&g_u8g2, 10, 90, "%08X-%08X-%08X", uid.uid2, uid.uid1, uid.uid0);

        u8g2_DrawBox(&g_u8g2, 0, OLED_HEIGHT - 24, OLED_WIDTH, 24);
        u8g2_SetDrawColor(&g_u8g2, 0);
        uint16_t st_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("按下返回", "Press to return"))) / 2;
        draw_lang_text(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("按下返回", "Press to return"), st_x, OLED_HEIGHT - 6, OLED_HEIGHT - 12);
        u8g2_SetDrawColor(&g_u8g2, 1);

    } while (u8g2_NextPage(&g_u8g2));

    // 等待按键返回
    EncoderState encoder_state;
    xQueueReceive(QUEUE_KEY, &encoder_state, portMAX_DELAY);
}

void reboot_callback(void)
{
    // 重启设备
    extern u8g2_t g_u8g2;

    u8g2_FirstPage(&g_u8g2);
    do
    {
        u8g2_DrawBox(&g_u8g2, 0, 0, OLED_WIDTH, 24);
        u8g2_SetDrawColor(&g_u8g2, 0);
        uint16_t title_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("重启", "Reboot"))) / 2;
        draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("重启", "Reboot"), title_x, 20, 16);
        u8g2_SetDrawColor(&g_u8g2, 1);

        {
            const char *reboot_text = OLANG("正在重启", "Rebooting...");
            if (g_oled_lang == OLED_LANG_CN)
            {
                uint16_t text_w = lang_text_width(&g_u8g2, cn_font_16, u8g2_font_ncenB18_tr, reboot_text);
                uint16_t text_x = (OLED_WIDTH - text_w) / 2;
                draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_ncenB18_tr, reboot_text, text_x, 75, 75);

                // 中文文案「正在重启」本身无省略号，固定补三个点（原逐帧动画因本函数只渲染一帧而失效）
                for (uint8_t i = 0; i < 3; i++)
                {
                    u8g2_DrawBox(&g_u8g2, text_x + text_w + 3 + i * 5, 73, 2, 2);
                }
            }
            else
            {
                // 英文严格照原厂：ncenB18_tr，左对齐 x=50，基线 y=70，"Rebooting..." 自带省略号
                u8g2_SetFont(&g_u8g2, u8g2_font_ncenB18_tr);
                u8g2_DrawStr(&g_u8g2, 50, 70, reboot_text);
            }
        }

    } while (u8g2_NextPage(&g_u8g2));

    // 延时后重启
    vTaskDelay(pdMS_TO_TICKS(2000));
    // 执行重启操作
    reboot_system();
}

/**
 * @brief 单元测试运行页面
 */
void unit_test_running_page(u8g2_t *u8g2, uint16_t p_angle, uint16_t q_angle, char sen_top, char sen_bottom, uint16_t running_tag)
{
    u8g2_FirstPage(u8g2);
    do
    {
        // 绘制标题栏
        u8g2_DrawBox(u8g2, 0, 0, OLED_WIDTH, 22);
        u8g2_SetDrawColor(u8g2, 0);
        uint16_t title_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("单元测试", "Unit Test"))) / 2;
        draw_lang_text(u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("单元测试", "Unit Test"), title_x, 19, 16);
        u8g2_SetDrawColor(u8g2, 1);

        // 绘制Q模型状态

        /* 绘制中心圆圈 */
        u8g2_DrawDisc(u8g2, running_tag, 100, 4, U8G2_DRAW_ALL);

        /* 绘制P模型状态文本 */
        char ut_buf[32] = {0};
        snprintf(ut_buf, sizeof(ut_buf), OLANG("P角度: %d", "p_ang:%d"), p_angle);
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, ut_buf, 20, 48, 48);
        snprintf(ut_buf, sizeof(ut_buf), OLANG("Q角度: %d", "q_angle:%d"), q_angle);
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, ut_buf, 20, 80, 80);
        snprintf(ut_buf, sizeof(ut_buf), OLANG("上传感: %d", "sen_t: %d"), sen_top);
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, ut_buf, 148, 48, 48);
        snprintf(ut_buf, sizeof(ut_buf), OLANG("下传感: %d", "sen_b: %d"), sen_bottom);
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, ut_buf, 148, 80, 80);
        // 状态栏
        u8g2_DrawBox(u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);
        u8g2_SetDrawColor(u8g2, 0);
        if (oled_msg.type != OLED_MSG_NULL)
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data)) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        else
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"))) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"), st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }

        u8g2_SetDrawColor(u8g2, 1);

    } while (u8g2_NextPage(u8g2));
}
/**
 * @brief 单元测试运行页面
 */
/**
 * @brief 打印Q电机位置表与实际金属传感器状态的对应关系（串口诊断用）
 * @note  在 Unit Test 中每移动到一个位置后调用一次，用来核对
 *        motor_loc_list[].pipe 是否与该位置实际被触发的传感器一致。
 *        OK 表示一致，NG 表示表错或电机零点偏移。
 *        无串口时，同一信息由 OLED 状态栏常驻显示（见 menu_item_unit_test）。
 *        注：本工程保留分体阀 Q 表相位（2,0,1,0），此诊断用于校验相位正确性。
 */
static void print_q_sen_map(_MOTOR_LOC point)
{
    uint8_t s1 = (uint8_t)READ_MET_SEN_1;
    uint8_t s2 = (uint8_t)READ_MET_SEN_2;
    uint8_t g = (uint8_t)Read_MET_Sensor();
    printf("[SENMAP] id=%d deg=%d pipe=%d -> s1=%d s2=%d g=%d %s\r\n",
           point.id, point.deg, point.pipe, s1, s2, g,
           (g == point.pipe) ? "OK" : "NG");
}

/**
 * @brief 在OLED状态栏常驻显示当前Q位置的传感器映射（无串口时使用）
 * @note  OLED消息4s无刷新会自动清除，故在Unit Test主循环中周期性刷新
 *        格式：id<位置号> p<期望pipe> s<sen1><sen2> g<组合值> OK/NG
 *        例："id2 p1 s01 g2 NG" = 该位置期望1号传感器，实际是2号被触发
 */
static void show_q_sen_map(void)
{
    uint8_t s1 = (uint8_t)READ_MET_SEN_1;
    uint8_t s2 = (uint8_t)READ_MET_SEN_2;
    uint8_t g = (uint8_t)Read_MET_Sensor();
    show_oled_msg(OLED_MSG_UPDATE, "id%u p%u s%u%u g%u %s",
                  main_sys_status.q_model.point.id,
                  main_sys_status.q_model.point.pipe,
                  s1, s2, g,
                  (g == main_sys_status.q_model.point.pipe) ? "OK" : "NG");
}

void menu_item_unit_test(void)
{
    // 执行标记

    uint8_t p_step = 0;
    uint8_t q_step = 0;

    uint16_t p_angle = 0;
    uint16_t q_angle = 0;

    uint8_t sen_top = 0;
    uint8_t sen_bottom = 0;

    uint16_t running_tag = 0;

    // 无条件进入测试模式

    main_sys_status.running_mode = SYS_MODE_SETTING;

    // 测试运行页面
    extern u8g2_t g_u8g2;

    EncoderState encoder_state;
    uint8_t long_pressed = 0;

    while (!long_pressed)
    {
        if (xQueueReceive(QUEUE_KEY, &encoder_state, pdMS_TO_TICKS(200)) == pdPASS)
        {

            switch (encoder_state)
            {
            case ENCODER_PUTH_LONG:
                long_pressed = 1;
                // 返回前设置系统运行模式为SYS_MODE_STARTING
                main_sys_status.running_mode = SYS_MODE_STARTING;
                break;
            case ENCODER_PUTH:
                if (p_step > 7)
                {
                    p_step = 0;
                }
                p_motor_run_point(motor_loc_list_p[p_step]);
                p_step++;
                break;
            case ENCODER_CW:
                if (q_step > 7)
                {
                    q_step = 0;
                }
                q_motor_run_point(motor_loc_list[q_step]);
                print_q_sen_map(motor_loc_list[q_step]);
                q_step++;
                break;
            case ENCODER_CCW:
                if (q_step < 1)
                {
                    q_step = 8;
                }
                q_motor_run_point(motor_loc_list[q_step]);
                print_q_sen_map(motor_loc_list[q_step]);
                q_step--;
                break;

            default:

                break;
            }
        }
        q_angle = zdt_get_motor_loc_abs(Q_MOTOR_ADDR, Q_MOTOR_IF, zdt_q_msg, Q_MOTOR_RATE);
        p_angle = zdt_get_motor_loc_abs(P_MOTOR_ADDR, P_MOTOR_IF, zdt_p_msg, P_MOTOR_RATE);
        sen_top = READ_MET_SEN_1;
        sen_bottom = READ_MET_SEN_2;
        if (running_tag > 255)
        {
            running_tag = 0;
        }
        running_tag++;

        /* 周期性刷新OLED状态栏的传感器映射信息（保持常驻，不被4s超时清掉） */
        show_q_sen_map();

        unit_test_running_page(&g_u8g2, p_angle, q_angle, sen_top, sen_bottom, running_tag);
    }
}

void show_oled_boot_page(u8g2_t *u8g2)
{
    // 进度条数值
    float progress = 0;
    while (progress < 1.0f)
    {

        // 1. 开始绘制（u8g2采用双缓冲/单缓冲，需先调用u8g2_FirstPage()进入绘制循环）
        u8g2_FirstPage(u8g2);
        do
        {
            draw_brand_text(u8g2, 45, 45);   // 开机 LOGO：中文/英文基线同为45

            u8g2_DrawFrame(u8g2, 10, 90, OLED_WIDTH - 20, 20); // 绘制边框

            u8g2_DrawBox(u8g2, 10, 90, (OLED_WIDTH - 20) * progress, 20); // 绘制进度条

        } while (u8g2_NextPage(u8g2)); // 结束绘制，刷新到屏幕
        // 更新进度
        progress += 0.02f;
        // 延时50ms
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    // 2. 动画结束后，停留2秒
    vTaskDelay(pdMS_TO_TICKS(500));
    // 3. 清屏，进入主界面
    u8g2_ClearDisplay(u8g2);
}

/**
 * @brief 初始化菜单
 * @param menu 菜单指针
 * @param items 菜单项数组
 * @param item_total 菜单项总数
 */
void menu_init(Menu *menu, MenuItem *items, uint8_t item_total)
{
    menu->items = items;
    menu->item_total = item_total;
    menu->cur_index = 0;
    menu->top_index = 0;
}

/**
 * @brief 处理菜单事件
 * @param event 事件类型
 */
void menu_handle_event(MenuEventType event)
{
    switch (event)
    {
    case MENU_EVENT_UP:
        if (g_menu.cur_index > 0)
        {
            g_menu.cur_index--;
            // 如果当前项移出可见区域，调整top_index
            if (g_menu.cur_index < g_menu.top_index)
            {
                g_menu.top_index--;
            }
        }
        break;

    case MENU_EVENT_DOWN:
        if (g_menu.cur_index < g_menu.item_total - 1)
        {
            g_menu.cur_index++;
            // 如果当前项移出可见区域，调整top_index
            if (g_menu.cur_index >= g_menu.top_index + MENU_VISIBLE_MAX)
            {
                g_menu.top_index++;
            }
        }
        break;

    case MENU_EVENT_ENTER:
        // 执行当前选中项的回调函数
        if (g_menu.items[g_menu.cur_index].callback != NULL)
        {
            g_menu.items[g_menu.cur_index].callback();
        }
        break;

    case MENU_EVENT_BACK:
        // 返回上一级菜单（如果有）
        // 这里可以添加多级菜单的处理逻辑
        break;

    default:
        break;
    }
}

/**
 * @brief 显示菜单页面
 * @param u8g2
 */
void show_oled_main_menu_page(u8g2_t *u8g2)
{
    u8g2_FirstPage(u8g2);
    do
    {
        // -------------------------- 第一段：标题栏（高亮，优雅醒目） --------------------------
        // 1. 标题栏背景（实心框，占据顶部22像素，形成视觉分区）
        u8g2_DrawBox(u8g2, 0, 0, OLED_WIDTH, 22);

        // 2. 标题文字（居中、加粗、反色显示，优雅突出）
        // 中文须用中文字库 + UTF8 接口（u8g2_DrawStr 只按 ASCII 解码）
        u8g2_SetDrawColor(u8g2, 0);               // 反色：黑底白字→白底黑字（标题栏背景为白，文字为黑）
        draw_menu_title(u8g2, MENU_TITLE);        // 中文 cn_font_16 / 英文原厂 ncenB14_tr
        u8g2_SetDrawColor(u8g2, 1);                  // 恢复默认绘制颜色

        // -------------------------- 第二段：菜单列表（核心，清晰规整） --------------------------
        // 1. 菜单列表背景（浅淡分隔，与标题栏/状态栏区分）
        u8g2_DrawFrame(u8g2, 0, 24, OLED_WIDTH, OLED_HEIGHT - 44); // 空心框，形成列表区域

        // 2. 绘制可见菜单项（循环绘制，支持滚动）
        uint16_t menu_y = 32;                  // 菜单列表起始y坐标（标题栏下方8像素，优雅间距）

        for (uint8_t i = g_menu.top_index; i < g_menu.top_index + MENU_VISIBLE_MAX; i++)
        {
            // 超出菜单总数，停止绘制
            if (i >= g_menu.item_total)
                break;

            // 选中项：突出显示（实心背景+反色文字，优雅醒目）
            if (i == g_menu.cur_index)
            {
                // 选中项背景（占据整行，高度与菜单项一致，无违和感）
                u8g2_DrawBox(u8g2, 2, menu_y - 6, OLED_WIDTH - 4, MENU_ITEM_H);

                // 选中项文字（反色显示，与背景形成对比）
                u8g2_SetDrawColor(u8g2, 0);
                draw_menu_item_text(u8g2, g_menu.items[i].item_name, menu_y);
                u8g2_SetDrawColor(u8g2, 1);
            }
            // 未选中项：正常显示（透明背景，清晰整洁）
            else
            {
                draw_menu_item_text(u8g2, g_menu.items[i].item_name, menu_y);
            }

            // 下一个菜单项y坐标偏移
            menu_y += MENU_ITEM_H;
        }

        // -------------------------- 第三段：状态栏（浅淡，辅助信息） --------------------------
        // 1. 状态栏背景（与标题栏呼应，占据底部24像素）
        u8g2_DrawBox(u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);

        // 2. 状态栏文字（居中、小字体、反色显示，不抢焦点）
        u8g2_SetDrawColor(u8g2, 0);
        draw_status_text(u8g2, MENU_STATUS);   // 中文 cn_font_12 / 英文原厂 6x10_tf
        u8g2_SetDrawColor(u8g2, 1);

    } while (u8g2_NextPage(u8g2));
}

/**
 * @brief 显示系统设置菜单
 * @param u8g2
 */
void show_oled_system_settings_menu_page(u8g2_t *u8g2)
{
    u8g2_FirstPage(u8g2);
    do
    {
        // -------------------------- 第一段：标题栏（高亮，优雅醒目） --------------------------
        // 1. 标题栏背景（实心框，占据顶部22像素，形成视觉分区）
        u8g2_DrawBox(u8g2, 0, 0, OLED_WIDTH, 22);

        // 2. 标题文字（居中、加粗、反色显示，优雅突出）
        u8g2_SetDrawColor(u8g2, 0);               // 反色：黑底白字→白底黑字（标题栏背景为白，文字为黑）
        draw_menu_title(u8g2, OLANG("系统设置", "System Settings")); // 中文 cn_font_16 / 英文原厂 ncenB14_tr
        u8g2_SetDrawColor(u8g2, 1);                         // 恢复默认绘制颜色

        // -------------------------- 第二段：菜单列表（核心，清晰规整） --------------------------
        // 1. 菜单列表背景（浅淡分隔，与标题栏/状态栏区分）
        u8g2_DrawFrame(u8g2, 0, 24, OLED_WIDTH, OLED_HEIGHT - 44); // 空心框，形成列表区域

        // 2. 绘制可见菜单项（循环绘制，支持滚动）
        uint16_t menu_y = 32;                  // 菜单列表起始y坐标（标题栏下方8像素，优雅间距）

        for (uint8_t i = system_settings_menu.top_index; i < system_settings_menu.top_index + MENU_VISIBLE_MAX; i++)
        {
            // 超出菜单总数，停止绘制
            if (i >= system_settings_menu.item_total)
                break;

            // 选中项：突出显示（实心背景+加粗文字，优雅醒目）
            if (i == system_settings_menu.cur_index)
            {
                // 选中项背景（占据整行，高度与菜单项一致，无违和感）
                u8g2_DrawBox(u8g2, 2, menu_y - 6, OLED_WIDTH - 4, MENU_ITEM_H);

                // 选中项文字（反色显示，与背景形成对比）
                u8g2_SetDrawColor(u8g2, 0);
                draw_menu_item_text(u8g2, system_settings_menu.items[i].item_name, menu_y);
                u8g2_SetDrawColor(u8g2, 1);
            }
            // 未选中项：正常显示（透明背景，清晰整洁）
            else
            {
                draw_menu_item_text(u8g2, system_settings_menu.items[i].item_name, menu_y);
            }

            // 下一个菜单项y坐标偏移
            menu_y += MENU_ITEM_H;
        }

        // -------------------------- 第三段：状态栏（浅淡，辅助信息） --------------------------
        // 1. 状态栏背景（与标题栏呼应，占据底部24像素）
        u8g2_DrawBox(u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);

        // 2. 状态栏文字（居中、小字体、反色显示，不抢焦点）
        u8g2_SetDrawColor(u8g2, 0);
        // 底部状态栏用操作提示语（不用原厂的页标题 "System Settings"，提示语更实用）
        draw_status_text(u8g2, OLANG("长按返回", "Long press to return"));
        u8g2_SetDrawColor(u8g2, 1);

    } while (u8g2_NextPage(u8g2));
}

/* ============================================================================
 * Serial Port（仅串口波特率修改）
 * System Settings → Serial Port 短按直接进入波特率编辑页，无二级菜单列表。
 * 按本工程约定不实现空闲超时退出，一律长按返回。
 * 编辑对象为 main_config.BaudRate（Modbus 保持寄存器可见），保存走既有的
 * sync_to_sysdb() / sync_to_modbus()，不改 Modbus 侧与以太网侧代码。
 * 注意：串口波特率由 mbif.c 启动时读取，需重启后生效。
 * ========================================================================== */

#define BAUD_SEL_CNT 6U

static const uint32_t s_baud_table[BAUD_SEL_CNT] = {
    9600UL, 19200UL, 38400UL, 57600UL, 115200UL, 230400UL
};

/**
 * @brief 保存串口波特率到 FlashDB 并刷新 Modbus 保持寄存器
 */
static void save_baudrate(uint32_t v)
{
    main_config.BaudRate = v;
    sync_to_sysdb();
    sync_to_modbus();   // 防止 sync_from_modbus() 用旧寄存器值回写覆盖新配置
}

/**
 * @brief 统一绘制参数编辑页：标题栏 + 边框 + 数值 + 说明 + 底部状态栏
 * @param title 页面标题
 * @param value 当前值文本
 * @param note 辅助说明
 * @param status 底部操作提示
 */
static void draw_edit_page(const char *title, const char *value,
                           const char *note, const char *status)
{
    u8g2_FirstPage(&g_u8g2);
    do
    {
        u8g2_DrawBox(&g_u8g2, 0, 0, OLED_WIDTH, 22);
        u8g2_SetDrawColor(&g_u8g2, 0);
        uint16_t title_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_16, u8g2_font_ncenB14_tr, title)) / 2;
        draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_ncenB14_tr, title, title_x, 19, 16);
        u8g2_SetDrawColor(&g_u8g2, 1);

        u8g2_DrawFrame(&g_u8g2, 0, 24, OLED_WIDTH, OLED_HEIGHT - 44);
        uint16_t value_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_16, u8g2_font_10x20_tf, value)) / 2;
        draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_10x20_tf, value, value_x, 58, 58);
        uint16_t note_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, note)) / 2;
        draw_lang_text(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, note, note_x, 94, 82);

        u8g2_DrawBox(&g_u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);
        u8g2_SetDrawColor(&g_u8g2, 0);
        if (oled_msg.type != OLED_MSG_NULL)
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data)) / 2;
            draw_lang_text(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        else
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, status)) / 2;
            draw_lang_text(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, status, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        u8g2_SetDrawColor(&g_u8g2, 1);
    } while (u8g2_NextPage(&g_u8g2));
}

/**
 * @brief 编辑页事件轮询（100ms 节拍，仅驱动重绘；无空闲超时）
 * @param st 输出编码器事件
 * @retval 1=收到按键 0=无事件
 */
static uint8_t edit_poll(EncoderState *st)
{
    if (xQueueReceive(QUEUE_KEY, st, pdMS_TO_TICKS(100)) == pdPASS)
    {
        return 1U;
    }
    return 0U;
}

#define NET_SETTING_ITEM_CNT  4U

/**
 * @brief 网络设置页绘制：标题 + 4 行 IP 参数（当前行 '*' / 光标行 '>'）+ 底栏
 * @param vals 4 行 × 4 段的临时编辑值
 * @param sel 当前选中行
 * @param editing 0=选择态 1=修改态
 * @param seg_idx 修改态下当前编辑段 0~3
 * @param status 底部操作提示
 */
static void draw_network_setup_page(uint8_t vals[NET_SETTING_ITEM_CNT][4],
                                    uint8_t sel, uint8_t editing, uint8_t seg_idx,
                                    const char *status)
{
    static const char *const labels_cn[NET_SETTING_ITEM_CNT] = {
        "网口IP", "子网掩码", "网关地址", "服务器IP"};
    static const char *const labels_en[NET_SETTING_ITEM_CNT] = {
        "IP", "Mask", "GW", "Server"};
    const char *const *labels = (g_oled_lang == OLED_LANG_CN) ? labels_cn : labels_en;
    char buf[64], seg[8];

    u8g2_FirstPage(&g_u8g2);
    do
    {
        u8g2_DrawBox(&g_u8g2, 0, 0, OLED_WIDTH, 22);
        u8g2_SetDrawColor(&g_u8g2, 0);
        const char *title = OLANG("网络设置", "Network Setup");
        uint16_t title_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_16, u8g2_font_ncenB14_tr, title)) / 2;
        draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_ncenB14_tr, title, title_x, 19, 16);
        u8g2_SetDrawColor(&g_u8g2, 1);

        u8g2_DrawFrame(&g_u8g2, 0, 24, OLED_WIDTH, OLED_HEIGHT - 44);

        /* 计算标签区宽度，使 4 行 IP 值左边界统一（上下对齐） */
        uint16_t label_max_w = 0U;
        for (uint8_t j = 0U; j < NET_SETTING_ITEM_CNT; j++)
        {
            uint16_t w = lang_text_width(&g_u8g2, cn_font_16, u8g2_font_9x15_tf, labels[j]);
            if (w > label_max_w)
            {
                label_max_w = w;
            }
        }
        uint16_t cursor_w = lang_text_width(&g_u8g2, cn_font_16, u8g2_font_9x15_tf, ">");
        uint16_t label_x  = 8U + cursor_w + 2U;
        uint16_t colon_x  = label_x + label_max_w + 2U;
        uint16_t value_x  = label_x + label_max_w + 10U;

        for (uint8_t i = 0U; i < NET_SETTING_ITEM_CNT; i++)
        {
            /* 中文字体 ascent=15/descent=0，行距 20 才能给段下划线留出空隙；英文保持 18 */
            uint16_t row_y = 42U + (uint16_t)i * ((g_oled_lang == OLED_LANG_CN) ? 20U : 18U);
            const char *cursor = (i != sel) ? " " : (editing ? "*" : ">");

            /* 光标 / 标签 / IP 值分三段绘制，IP 值左边界固定 -> 上下对齐 */
            draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_9x15_tf, cursor, 8U, row_y, row_y);
            draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_9x15_tf, labels[i], label_x, row_y, row_y);
            draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_9x15_tf, ":", colon_x, row_y, row_y);
            snprintf(buf, sizeof(buf), "%u.%u.%u.%u",
                     (unsigned)vals[i][0], (unsigned)vals[i][1],
                     (unsigned)vals[i][2], (unsigned)vals[i][3]);
            draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_9x15_tf, buf, value_x, row_y, row_y);

            /* 修改态当前段加下划线（参考 Oil_Pump_Control 段编辑视觉） */
            if (editing && i == sel)
            {
                uint16_t x = value_x;
                for (uint8_t s = 0U; s < 4U; s++)
                {
                    snprintf(seg, sizeof(seg), "%u", (unsigned)vals[i][s]);
                    uint16_t w = lang_text_width(&g_u8g2, cn_font_16, u8g2_font_9x15_tf, seg);
                    if (s == seg_idx)
                    {
                        uint16_t underline_y = row_y + ((g_oled_lang == OLED_LANG_CN) ? 1U : 2U);
                        u8g2_DrawLine(&g_u8g2, x, underline_y, (uint16_t)(x + w - 1U), underline_y);
                    }
                    x += w;
                    if (s < 3U)
                    {
                        x += lang_text_width(&g_u8g2, cn_font_16, u8g2_font_9x15_tf, ".");
                    }
                }
            }
        }

        u8g2_DrawBox(&g_u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);
        u8g2_SetDrawColor(&g_u8g2, 0);
        if (oled_msg.type != OLED_MSG_NULL)
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data)) / 2;
            draw_lang_text(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        else
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, status)) / 2;
            draw_lang_text(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, status, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        u8g2_SetDrawColor(&g_u8g2, 1);
    } while (u8g2_NextPage(&g_u8g2));
}

/**
 * @brief 系统设置 → 网络设置：单页面四行编辑，重启生效
 */
void network_settings_callback(void)
{
    uint8_t vals[NET_SETTING_ITEM_CNT][4];
    uint8_t *const fields[NET_SETTING_ITEM_CNT] = {
        g_net_cfg.ip, g_net_cfg.netmask, g_net_cfg.gateway, g_net_cfg.server_ip};
    uint8_t sel = 0U;
    uint8_t editing = 0U;
    uint8_t seg_idx = 0U;
    const char *status_sel = OLANG("旋转选行，按下编辑，长按返回", "Rotate Select | Press Edit | Long Back");
    const char *status_edit = OLANG("旋转调值，按下切段，再按确认，长按返回", "Rotate +/- | Next Seg | OK | Long Back");
    EncoderState st;
    uint8_t run = 1U;
    uint32_t cfg_ver = g_net_cfg_ver; /* 进页快照：配网报文改写配置时版本号++ */

    for (uint8_t i = 0U; i < NET_SETTING_ITEM_CNT; i++)
    {
        memcpy(vals[i], fields[i], 4U);
    }

    while (run)
    {
        /* 本页打开期间若收到配网报文：重载最新配置并复位编辑态，避免旧快照覆盖配网结果 */
        if (g_net_cfg_ver != cfg_ver)
        {
            cfg_ver = g_net_cfg_ver;
            for (uint8_t i = 0U; i < NET_SETTING_ITEM_CNT; i++)
            {
                memcpy(vals[i], fields[i], 4U);
            }
            sel = 0U;
            editing = 0U;
            seg_idx = 0U;
            show_oled_msg(OLED_MSG_UPDATE, OLANG("网络设置已改", "Network settings changed"));
        }

        draw_network_setup_page(vals, sel, editing, seg_idx,
                                editing ? status_edit : status_sel);
        if (edit_poll(&st) == 0U)
        {
            continue;
        }
        switch (st)
        {
        case ENCODER_CW:
        case ENCODER_CCW:
            if (editing)
            {
                int16_t v = (int16_t)vals[sel][seg_idx] + ((st == ENCODER_CW) ? 1 : -1);
                if (v < 0) v = 0;
                if (v > 255) v = 255;
                vals[sel][seg_idx] = (uint8_t)v;
            }
            else
            {
                sel = (uint8_t)((sel + 1U) % NET_SETTING_ITEM_CNT);
            }
            break;
        case ENCODER_PUTH:
            if (editing)
            {
                if (seg_idx < 3U)
                {
                    seg_idx++;
                }
                else
                {
                    /* 第 4 段再短按：确认保存该项 */
                    memcpy(fields[sel], vals[sel], 4U);
                    net_config_save();
                    show_oled_msg(OLED_MSG_UPDATE, OLANG("保存成功，重启生效", "Saved! Reboot to apply"));
                    editing = 0U;
                    seg_idx = 0U;
                }
            }
            else
            {
                editing = 1U;
                seg_idx = 0U;
            }
            break;
        case ENCODER_PUTH_LONG:
            run = 0U;   /* 未确认的临时修改不写回 */
            break;
        default:
            break;
        }
    }
}

/**
 * @brief 波特率编辑页：6 档枚举，短按保存，长按返回
 */
static void edit_baud_page(void)
{
    uint8_t sel = 0U;
    char val_buf[40];
    const char *note = OLANG("（设置后重启生效）", "Modbus/DB config - reboot to apply");
    const char *status = OLANG("旋转选择，按下保存，长按返回", "Rotate +/- | Press Save | Long Back");
    EncoderState st;
    uint8_t run = 1U;

    for (uint8_t i = 0U; i < BAUD_SEL_CNT; i++)
    {
        if (s_baud_table[i] == main_config.BaudRate)
        {
            sel = i;
            break;
        }
    }

    while (run)
    {
        snprintf(val_buf, sizeof(val_buf), OLANG("波特率: %lu", "Rate: %lu"), (unsigned long)s_baud_table[sel]);
        draw_edit_page(OLANG("串口设置", "Serial Port"), val_buf, note, status);
        if (edit_poll(&st) == 0U)
        {
            continue;
        }
        switch (st)
        {
        case ENCODER_CW:
            if (sel < BAUD_SEL_CNT - 1U) sel++;
            break;
        case ENCODER_CCW:
            if (sel > 0U) sel--;
            break;
        case ENCODER_PUTH:
            save_baudrate(s_baud_table[sel]);
            show_oled_msg(OLED_MSG_UPDATE, OLANG("保存成功", "Save!"));
            break;
        case ENCODER_PUTH_LONG:
            run = 0U;
            break;
        default:
            break;
        }
    }
}

/**
 * @brief Serial Port 入口：直接进入串口波特率编辑页（无二级菜单列表）
 */
void serial_port_settings_callback(void)
{
    edit_baud_page();
}

/* ============================================================================
 * P/Q 模型速度设置（ZDT 电机转速）
 * 两层交互（参考 Oil_Pump_Control 的 PID P/I/D 三合一设置页）：
 *   1) 选择态（默认）：旋转在"最大速度 / 目标速度"两项之间移动光标（光标行前缀 '>'），
 *      短按进入该项的修改态；
 *   2) 修改态：光标行前缀由 '>' 变为 '*'，旋转调值（步进 50，下限 200，
 *      最大速度项上限 3000、目标速度项上限为最大速度），
 *      短按确认并退回选择态；
 *   3) 长按：直接返回上一级，不保存（保存仅在修改态短按确认时进行）。
 *
 * 存储：复用 injector_config 的两个既有字段（Modbus 侧结构体，不新增字段）：
 *   - maxMotorSpeed  = 最大速度（上限）
 *   - baseMotorSpeed = 目标速度（实际使用值）
 * 两个页面（P/Q Model Speed）共用同一个编辑器，最终存的是同一份值。
 * 保存走 sync_to_sysdb()（落 FlashDB，掉电保留）+ sync_to_modbus()
 * （刷新保持寄存器 209/210 与 211/212，使上位机可读到新值）。
 *
 * 注意：当前阶段"不同步到电机下发 buffer" —— motor_zdt.c 中 0xFB/0xFD
 * 位置命令的速度字段仍是硬编码 0x08FF，本页设定值暂不改变实际下发内容；
 * 待后续把该字段改为读取本值后才真正生效。
 * 无空闲超时返回。
 * ========================================================================== */

#define MOTOR_SPEED_MIN_RPM   200U
#define MOTOR_SPEED_MAX_RPM   3000U
#define MOTOR_SPEED_STEP_RPM  50U

// 速度设置页的两个可选项
#define MOTOR_SPEED_ITEM_MAX   0U   // 最大速度
#define MOTOR_SPEED_ITEM_BASE  1U   // 目标速度
#define MOTOR_SPEED_ITEM_CNT   2U

/**
 * @brief 速度设置页绘制：两行文本，光标项用前缀标记
 *        选择态（上下移动光标）用 '>'，进入修改后该行变为 '*'
 * @param title 页面标题
 * @param max_val 最大速度值
 * @param base_val 目标速度值
 * @param sel 当前选中项（MOTOR_SPEED_ITEM_MAX / _BASE）
 * @param editing 0=选择态（光标 '>'） 1=修改态（当前项 '*'）
 * @param status 底部操作提示
 */
static void draw_motor_speed_page(const char *title, uint16_t max_val,
                                  uint16_t base_val, uint8_t sel,
                                  uint8_t editing, const char *status)
{
    char buf[40];
    const char *labels[MOTOR_SPEED_ITEM_CNT];
    uint16_t vals[MOTOR_SPEED_ITEM_CNT];

    labels[0] = OLANG("最大速度", "Max Speed");
    labels[1] = OLANG("目标速度", "Target Speed");
    vals[0] = max_val;
    vals[1] = base_val;

    u8g2_FirstPage(&g_u8g2);
    do
    {
        // 标题栏（与本工程其他页面一致：白底黑字）
        u8g2_DrawBox(&g_u8g2, 0, 0, OLED_WIDTH, 22);
        u8g2_SetDrawColor(&g_u8g2, 0);
        uint16_t title_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_16, u8g2_font_ncenB14_tr, title)) / 2;
        draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_ncenB14_tr, title, title_x, 19, 16);
        u8g2_SetDrawColor(&g_u8g2, 1);

        // 内容区边框
        u8g2_DrawFrame(&g_u8g2, 0, 24, OLED_WIDTH, OLED_HEIGHT - 44);

        // 两行：选中项用 '*' 前缀标记（不用反白框，避免高亮框与上边线贴边）
        // 行距 32px、字体高 15px，两行在内容框内上下留白均衡
        // 中英文同结构：单行合并，'>' 选择态 / '*' 修改态前缀，行距 32px
        // 英文只做文案翻译，字体沿用原厂速度页的值字体 10x20_tf
        // 行起点 48：16px 中文字形占[32,48]，离标题栏(22)与内容区边框(24)都不贴边
        for (uint8_t i = 0; i < MOTOR_SPEED_ITEM_CNT; i++)
        {
            uint16_t row_y = 48 + (uint16_t)i * 32U;
            if (i != sel)
            {
                // 非光标行：留空
                snprintf(buf, sizeof(buf), OLANG(" %s: %u 转", " %s: %u RPM"), labels[i], (unsigned)vals[i]);
            }
            else if (editing)
            {
                // 光标行进入修改态：'>' 变为 '*'
                snprintf(buf, sizeof(buf), OLANG("*%s: %u 转", "*%s: %u RPM"), labels[i], (unsigned)vals[i]);
            }
            else
            {
                // 选择态：光标行用 '>'
                snprintf(buf, sizeof(buf), OLANG(">%s: %u 转", ">%s: %u RPM"), labels[i], (unsigned)vals[i]);
            }
            draw_lang_text(&g_u8g2, cn_font_16, u8g2_font_10x20_tf, buf, 8, row_y, row_y);
        }

        // 底部状态栏
        u8g2_DrawBox(&g_u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);
        u8g2_SetDrawColor(&g_u8g2, 0);
        if (oled_msg.type != OLED_MSG_NULL)
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data)) / 2;
            draw_lang_text(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        else
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, status)) / 2;
            draw_lang_text(&g_u8g2, cn_font_12, u8g2_font_6x10_tf, status, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        u8g2_SetDrawColor(&g_u8g2, 1);
    } while (u8g2_NextPage(&g_u8g2));
}

/**
 * @brief 保存当前速度设定到 FlashDB 并刷新 Modbus 保持寄存器
 */
static void save_motor_speed_config(void)
{
    sync_to_sysdb();   // 落 FlashDB，掉电保留
    sync_to_modbus();  // 刷新保持寄存器 209/210、211/212，供上位机读取
}

/**
 * @brief 电机速度设置页（选择态 / 修改态 两层）
 * @param title 页面标题
 */
static void edit_motor_speed_page(const char *title)
{
    uint16_t max_val = injector_config.maxMotorSpeed;
    uint16_t base_val = injector_config.baseMotorSpeed;
    uint8_t sel = MOTOR_SPEED_ITEM_MAX;      // 当前选中项
    uint8_t editing = 0U;                    // 0=选择态 1=修改态
    const char *status_sel = OLANG("旋转选择，按下修改，长按返回", "Rotate Select | Press Edit | Long Back");
    const char *status_edit = OLANG("旋转调节，按下确认，长按返回", "Rotate +/- | Press OK | Long Back");
    EncoderState st;
    uint8_t run = 1U;

    while (run)
    {
        draw_motor_speed_page(title, max_val, base_val, sel, editing,
                              editing ? status_edit : status_sel);
        if (edit_poll(&st) == 0U)
        {
            continue;
        }
        switch (st)
        {
        case ENCODER_CW:
        case ENCODER_CCW:
            if (editing)
            {
                // 修改态：旋转调值。
                // 上限按项区分：最大速度项用绝对上限 MOTOR_SPEED_MAX_RPM（否则以其自身为上限会被钳死、无法增大）；
                // 目标速度项以最大速度为上限，保证 base <= max。
                uint16_t limit = (sel == MOTOR_SPEED_ITEM_MAX) ? MOTOR_SPEED_MAX_RPM : max_val;
                if (limit < MOTOR_SPEED_MIN_RPM)
                {
                    limit = MOTOR_SPEED_MIN_RPM;
                }
                uint16_t *cur = (sel == MOTOR_SPEED_ITEM_MAX) ? &max_val : &base_val;
                if (st == ENCODER_CW)
                {
                    if (*cur <= limit - MOTOR_SPEED_STEP_RPM) *cur += MOTOR_SPEED_STEP_RPM;
                    else *cur = limit;
                }
                else
                {
                    if (*cur >= MOTOR_SPEED_MIN_RPM + MOTOR_SPEED_STEP_RPM) *cur -= MOTOR_SPEED_STEP_RPM;
                    else *cur = MOTOR_SPEED_MIN_RPM;
                }
                // 调小最大速度时若已低于目标速度，则同步压低目标速度，保持 base <= max
                if (sel == MOTOR_SPEED_ITEM_MAX && max_val < base_val)
                {
                    base_val = max_val;
                }
            }
            else
            {
                // 选择态：旋转在两项之间移动选择
                sel = (uint8_t)((sel + 1U) % MOTOR_SPEED_ITEM_CNT);
            }
            break;
        case ENCODER_PUTH:
            if (editing)
            {
                // 修改态短按：确认当前项并退回选择态
                if (sel == MOTOR_SPEED_ITEM_MAX)
                {
                    injector_config.maxMotorSpeed = max_val;
                }
                else
                {
                    injector_config.baseMotorSpeed = base_val;
                }
                save_motor_speed_config();
                show_oled_msg(OLED_MSG_UPDATE, OLANG("保存成功", "Save!"));
                editing = 0U;
            }
            else
            {
                // 选择态短按：进入当前项的修改态
                editing = 1U;
            }
            break;
        case ENCODER_PUTH_LONG:
            // 长按：直接返回上一级，不写 Flash（与波特率页一致，避免 FlashDB 写入延时）
            // 保存只由修改态短按确认完成；若调了值未短按确认就长按退出，改动不生效
            run = 0U;
            break;
        default:
            break;
        }
    }
}

/**
 * @brief P模型速度设置的回调函数
 */
void p_model_speed_settings_callback(void)
{
    edit_motor_speed_page(OLANG("P电机转速", "P Model Speed"));
}

/**
 * @brief Q模型速度设置的回调函数
 */
void q_model_speed_settings_callback(void)
{
    edit_motor_speed_page(OLANG("Q电机转速", "Q Model Speed"));
}

/**
 * @brief 恢复出厂设置
 */

void restore_factory_settings_callback(void)
{
    // 停止系统运行，进入设置模式
    main_sys_status.running_mode = SYS_MODE_SETTING;

    // Q模型初始化页面
    extern u8g2_t g_u8g2;


    // 进度条位置
    float progress = 0;


    // 等待长按返回
    EncoderState encoder_state;
    uint8_t long_pressed = 0;

    while (!long_pressed)
    {
        show_restore_factory_settings_page(&g_u8g2, progress);
        if (xQueueReceive(QUEUE_KEY, &encoder_state, pdMS_TO_TICKS(100)) == pdPASS)
        {

            switch (encoder_state)
            {
            case ENCODER_PUTH_LONG:
                long_pressed = 1;
                // 返回前设置系统运行模式为SYS_MODE_STARTING
                main_sys_status.running_mode = SYS_MODE_STARTING;
                break;
            case ENCODER_PUTH:
                 // 判断进度条是不是在1，如果没有满，不做任何操作，如果满了，进行数据库反初始化并重启
                if(progress == 1)
                {
                    // 反初始化数据库
                    deinit_sysdb();
                    // 重启系统
                    reboot_system();
                }
            
                break;
            case ENCODER_CW:
                if(progress < 1)
                {
                    progress += 0.1f;
                    if(progress > 1)
                    {
                        progress = 1;
                    }
                }
                break;
            case ENCODER_CCW:
              if(progress > 0)
                {
                    progress -= 0.1f;
                    if(progress < 0)
                    {
                        progress = 0;
                    }
                }
                break;

            default:
                break;
            }
        }
    }
}

/**
 * @brief 恢复出厂设置的显示函数
 */
void show_restore_factory_settings_page(u8g2_t *u8g2 , float progress)
{
    u8g2_FirstPage(u8g2);
    do
    {
        // 绘制标题栏
        u8g2_DrawBox(u8g2, 0, 0, OLED_WIDTH, 22);
        u8g2_SetDrawColor(u8g2, 0);
        uint16_t title_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("恢复出厂", "RESTORE FACTORY"))) / 2;
        draw_lang_text(u8g2, cn_font_16, u8g2_font_ncenB14_tr, OLANG("恢复出厂", "RESTORE FACTORY"), title_x, 19, 16);
        u8g2_SetDrawColor(u8g2, 1);

        uint16_t cfm_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_16, u8g2_font_9x15_tf, OLANG("确认恢复出厂设置", "Confirm factory reset"))) / 2;
        draw_lang_text(u8g2, cn_font_16, u8g2_font_9x15_tf, OLANG("确认恢复出厂设置", "Confirm factory reset"), cfm_x, 62, 60);

        u8g2_DrawFrame(u8g2, 10, 70, OLED_WIDTH - 20, 20); // 绘制边框

        u8g2_DrawBox(u8g2, 10, 70, (OLED_WIDTH - 20) * progress, 20); // 绘制进度条

        // 状态栏
        u8g2_DrawBox(u8g2, 0, OLED_HEIGHT - 18, OLED_WIDTH, 18);
        u8g2_SetDrawColor(u8g2, 0);
        if (oled_msg.type != OLED_MSG_NULL)
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data)) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, oled_msg.data, st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }
        else
        {
            uint16_t st_x = (OLED_WIDTH - lang_text_width(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"))) / 2;
            draw_lang_text(u8g2, cn_font_12, u8g2_font_6x10_tf, OLANG("长按返回", "Long press to return"), st_x, OLED_HEIGHT - 3, OLED_HEIGHT - 6);
        }

        u8g2_SetDrawColor(u8g2, 1);

    } while (u8g2_NextPage(u8g2));
}

/**
 *  @brief 系统设置次级菜单事件处理函数
 *  @param event 事件类型
 *  @param menu  菜单控制标志的指针
 */

void system_settings_menu_handle_event(MenuEventType event, uint8_t *menu)
{
    switch (event)
    {
    case MENU_EVENT_UP:
        if (system_settings_menu.cur_index > 0)
        {
            system_settings_menu.cur_index--;
            // 如果当前项移出可见区域，调整top_index
            if (system_settings_menu.cur_index < system_settings_menu.top_index)
            {
                system_settings_menu.top_index--;
            }
        }
        break;

    case MENU_EVENT_DOWN:
        if (system_settings_menu.cur_index < system_settings_menu.item_total - 1)
        {
            system_settings_menu.cur_index++;
            // 如果当前项移出可见区域，调整top_index
            if (system_settings_menu.cur_index >= system_settings_menu.top_index + MENU_VISIBLE_MAX)
            {
                system_settings_menu.top_index++;
            }
        }
        break;

    case MENU_EVENT_ENTER:
        // 执行当前选中项的回调函数
        if (system_settings_menu.items[system_settings_menu.cur_index].callback != NULL)
        {
            system_settings_menu.items[system_settings_menu.cur_index].callback();
        }
        else
        {
            //  没有回调函数默认为返回
            *menu = 0; // 这里可以设置为返回上一级菜单的标志
        }
        break;

    case MENU_EVENT_BACK:
        // 长按返回上一级菜单
        *menu = 0;
        break;

    default:
        break;
    }
}
