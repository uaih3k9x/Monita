#include "lvgl_ui.h"
#include "lvgl.h"
#include "display.h"             // display_blit, LCD_W/H
#include "touch.h"               // g_touched / g_tx / g_ty
#include "net.h"                 // net_info
#include "mood.h"                // g_stat
#include "version.h"             // FW_VERSION
#include "esp_timer.h"
#include "esp_heap_caps.h"

volatile int  g_user_bright   = 70;
volatile bool g_badge_refresh = false;
volatile bool g_lvgl_exit     = false;
volatile bool g_cyn_mode      = false;

static bool s_touch_enabled = false;            // 包挂默认锁触摸；由主循环按键解锁
static lv_obj_t *s_dash, *s_settings;           // 两个屏

// Dashboard 控件
static lv_obj_t *d_pill_lbl;                    // 顶部状态胶囊文字
static lv_obj_t *d_ra, *d_rl;                   // RSRP 弧表 + 数值
static lv_obj_t *d_sa, *d_sl;                   // SINR 弧表 + 数值
static lv_obj_t *d_chart, *d_peak, *d_speed;    // 吞吐卡片图表 + 峰值 + 底部实时速率
static lv_chart_series_t *d_dl, *d_ul;          // DL(绿) / UL(琥珀) KB/s

// Settings 控件
static lv_obj_t *s_bright_slider;               // 亮度滑块
static lv_obj_t *s_bright_val;                  // 亮度百分比标签
static lv_obj_t *s_refresh_lbl;                 // Badge 按钮文字
static lv_obj_t *s_cyn_btn, *s_cyn_lbl;         // Cyn Mode 开关按钮
static lv_timer_t *s_refresh_timer = NULL;      // 1800ms 一次性复位定时器
static lv_obj_t *s_wifi;                        // 系统信息卡片多行标签

#define RSRP_ARC_MIN   -120
#define RSRP_ARC_MAX   -60
#define SINR_ARC_MIN   -5
#define SINR_ARC_MAX   30

#define COL_BG_PILL     0x141822
#define COL_BD_PILL     0x263042
#define COL_BG_CARD     0x11151E
#define COL_BD_CARD     0x222A3A
#define COL_ARC_TRACK   0x222834
#define COL_CHART_DIV   0x1F2636
#define COL_BTN_SEC_BG  0x1B2332
#define COL_BTN_SEC_BD  0x334155
#define COL_BTN_PRI_BG  0x0EA5E9
#define COL_CYAN        0x38BDF8
#define COL_GREEN       0x22C55E
#define COL_AMBER       0xF59E0B
#define COL_RED         0xEF4444
#define COL_TEXT_LIGHT  0xE2E8F0
#define COL_TEXT_MUTED  0x94A3B8
#define COL_TEXT_DIM    0x64748B
#define COL_DOT_DIM     0x363E4F

static uint32_t tick_cb(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static int clamp_i(int v, int lo, int hi)
{
    return v < lo ? lo : (v > hi ? hi : v);
}

// flush：LVGL 直接渲染为 RGB565_SWAPPED → 复用面板分块推屏（同步，DMA 完才返回）
static void flush_cb(lv_display_t *d, const lv_area_t *a, uint8_t *px)
{
    int w = a->x2 - a->x1 + 1, h = a->y2 - a->y1 + 1;
    display_blit(px, a->x1, a->y1, w, h);
    lv_display_flush_ready(d);
}

static void indev_cb(lv_indev_t *i, lv_indev_data_t *data)
{
    (void)i;
    if (s_touch_enabled && g_touched) {
        data->state = LV_INDEV_STATE_PRESSED;
        data->point.x = g_tx;
        data->point.y = g_ty;
    } else {
        data->state = LV_INDEV_STATE_RELEASED;
    }
}

static void slider_cb(lv_event_t *e)
{
    int v = lv_slider_get_value((lv_obj_t *)lv_event_get_target(e));
    g_user_bright = v;
    display_brightness(v);
    if (s_bright_val) lv_label_set_text_fmt(s_bright_val, "%d%%", v);
}

static void refresh_reset_cb(lv_timer_t *t)
{
    (void)t;
    s_refresh_timer = NULL;
    if (s_refresh_lbl) lv_label_set_text(s_refresh_lbl, "Badge");
}

static void refresh_cb(lv_event_t *e)
{
    (void)e;
    g_badge_refresh = true;
    if (s_refresh_lbl) lv_label_set_text(s_refresh_lbl, "Queued!");
    if (s_refresh_timer) {
        lv_timer_reset(s_refresh_timer);
    } else {
        s_refresh_timer = lv_timer_create(refresh_reset_cb, 1800, NULL);
        lv_timer_set_repeat_count(s_refresh_timer, 1);
    }
}

static void back_cb(lv_event_t *e)
{
    (void)e;
    g_lvgl_exit = true;
}

static void cyn_sync_style(void)
{
    if (!s_cyn_btn || !s_cyn_lbl) return;
    if (g_cyn_mode) {
        lv_obj_set_style_bg_color(s_cyn_btn, lv_color_hex(0x3A2E08), 0);
        lv_obj_set_style_border_color(s_cyn_btn, lv_color_hex(0xFFD43B), 0);
        lv_obj_set_style_text_color(s_cyn_lbl, lv_color_hex(0xFFE066), 0);
        lv_label_set_text(s_cyn_lbl, "Cyn: ON");
    } else {
        lv_obj_set_style_bg_color(s_cyn_btn, lv_color_hex(COL_BTN_SEC_BG), 0);
        lv_obj_set_style_border_color(s_cyn_btn, lv_color_hex(COL_BTN_SEC_BD), 0);
        lv_obj_set_style_text_color(s_cyn_lbl, lv_color_hex(COL_TEXT_LIGHT), 0);
        lv_label_set_text(s_cyn_lbl, "Cyn: OFF");
    }
}

static void cyn_cb(lv_event_t *e)
{
    (void)e;
    g_cyn_mode = !g_cyn_mode;
    cyn_sync_style();
}

// 底部页码指示点（4 个 6×6 小圆点，居中于 y=414）
static void make_page_dots(lv_obj_t *parent, int active_idx)
{
    const int count = 4;
    const int size = 6;
    const int gap = 10;
    const int total_w = count * size + (count - 1) * gap;
    const int start_x = -(total_w / 2) + (size / 2);

    for (int i = 0; i < count; i++) {
        lv_obj_t *dot = lv_obj_create(parent);
        lv_obj_set_size(dot, size, size);
        lv_obj_set_style_radius(dot, LV_RADIUS_CIRCLE, 0);
        lv_obj_set_style_border_width(dot, 0, 0);
        lv_obj_set_style_pad_all(dot, 0, 0);
        lv_obj_set_style_bg_color(dot,
            i == active_idx ? lv_color_hex(COL_CYAN) : lv_color_hex(COL_DOT_DIM), 0);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_SCROLLABLE);
        lv_obj_remove_flag(dot, LV_OBJ_FLAG_CLICKABLE);
        lv_obj_align(dot, LV_ALIGN_TOP_MID, start_x + i * (size + gap), 414);
    }
}

// 统一深色圆角卡片容器
static lv_obj_t *make_card(lv_obj_t *parent, int w, int h, int y, int pad)
{
    lv_obj_t *c = lv_obj_create(parent);
    lv_obj_set_size(c, w, h);
    lv_obj_align(c, LV_ALIGN_TOP_MID, 0, y);
    lv_obj_set_style_bg_color(c, lv_color_hex(COL_BG_CARD), 0);
    lv_obj_set_style_bg_opa(c, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(c, lv_color_hex(COL_BD_CARD), 0);
    lv_obj_set_style_border_width(c, 1, 0);
    lv_obj_set_style_radius(c, 14, 0);
    lv_obj_set_style_pad_all(c, pad, 0);
    lv_obj_set_style_shadow_width(c, 0, 0);
    lv_obj_remove_flag(c, LV_OBJ_FLAG_SCROLLABLE);
    return c;
}

// 只读圆形弧表：圆角端点 + 内嵌标题/大数字/单位
static lv_obj_t *make_gauge(lv_obj_t *parent, int x_off, int min, int max,
                            const char *caption, const char *unit,
                            lv_color_t init_col, lv_obj_t **out_val_lbl)
{
    lv_obj_t *a = lv_arc_create(parent);
    lv_obj_set_size(a, 142, 142);
    lv_obj_align(a, LV_ALIGN_TOP_MID, x_off, 62);
    lv_arc_set_range(a, min, max);
    lv_arc_set_value(a, min);
    lv_obj_remove_style(a, NULL, LV_PART_KNOB);
    lv_obj_remove_flag(a, LV_OBJ_FLAG_CLICKABLE);
    lv_obj_set_style_arc_width(a, 11, LV_PART_MAIN);
    lv_obj_set_style_arc_width(a, 11, LV_PART_INDICATOR);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_MAIN);
    lv_obj_set_style_arc_rounded(a, true, LV_PART_INDICATOR);
    lv_obj_set_style_arc_color(a, lv_color_hex(COL_ARC_TRACK), LV_PART_MAIN);
    lv_obj_set_style_arc_color(a, init_col, LV_PART_INDICATOR);

    lv_obj_t *cap = lv_label_create(a);
    lv_obj_set_style_text_font(cap, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(cap, lv_color_hex(COL_TEXT_MUTED), 0);
    lv_label_set_text(cap, caption);
    lv_obj_align(cap, LV_ALIGN_CENTER, 0, -28);

    lv_obj_t *val = lv_label_create(a);
    lv_obj_set_width(val, 104);
    lv_obj_set_style_text_align(val, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(val, &lv_font_montserrat_26, 0);
    lv_obj_set_style_text_color(val, lv_color_white(), 0);
    lv_label_set_text(val, "--");
    lv_obj_align(val, LV_ALIGN_CENTER, 0, -1);

    lv_obj_t *u = lv_label_create(a);
    lv_obj_set_style_text_font(u, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(u, lv_color_hex(COL_TEXT_DIM), 0);
    lv_label_set_text(u, unit);
    lv_obj_align(u, LV_ALIGN_CENTER, 0, 24);

    *out_val_lbl = val;
    return a;
}

static void build_dash(void)
{
    s_dash = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_dash, lv_color_black(), 0);
    lv_obj_set_style_text_color(s_dash, lv_color_white(), 0);
    lv_obj_remove_flag(s_dash, LV_OBJ_FLAG_SCROLLABLE);

    // 1. 顶部状态胶囊 (y=22, 196×26, radius 13)
    lv_obj_t *pill = lv_obj_create(s_dash);
    lv_obj_set_size(pill, 196, 26);
    lv_obj_align(pill, LV_ALIGN_TOP_MID, 0, 22);
    lv_obj_set_style_bg_color(pill, lv_color_hex(COL_BG_PILL), 0);
    lv_obj_set_style_bg_opa(pill, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(pill, lv_color_hex(COL_BD_PILL), 0);
    lv_obj_set_style_border_width(pill, 1, 0);
    lv_obj_set_style_radius(pill, 13, 0);
    lv_obj_set_style_pad_all(pill, 0, 0);
    lv_obj_set_style_shadow_width(pill, 0, 0);
    lv_obj_remove_flag(pill, LV_OBJ_FLAG_SCROLLABLE);

    d_pill_lbl = lv_label_create(pill);
    lv_obj_set_width(d_pill_lbl, 184);
    lv_obj_set_style_text_align(d_pill_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(d_pill_lbl, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(d_pill_lbl, lv_color_hex(COL_TEXT_LIGHT), 0);
    lv_label_set_text(d_pill_lbl, "-  B-  --C");
    lv_obj_center(d_pill_lbl);

    // 2. 双信号弧表 (y=62, x=±82, 142×142)
    d_ra = make_gauge(s_dash, -82, RSRP_ARC_MIN, RSRP_ARC_MAX,
                      "RSRP", "dBm", lv_color_hex(COL_GREEN), &d_rl);
    d_sa = make_gauge(s_dash, 82, SINR_ARC_MIN, SINR_ARC_MAX,
                      "SINR", "dB", lv_color_hex(COL_CYAN), &d_sl);

    // 3. 吞吐卡片 (y=218, 296×120, radius 14, pad 8)
    lv_obj_t *card = make_card(s_dash, 296, 120, 218, 8);

    // 卡片头部左侧：DL / UL 图例圆点
    lv_obj_t *dl_dot = lv_obj_create(card);
    lv_obj_set_size(dl_dot, 8, 8);
    lv_obj_set_style_radius(dl_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(dl_dot, lv_color_hex(COL_GREEN), 0);
    lv_obj_set_style_border_width(dl_dot, 0, 0);
    lv_obj_remove_flag(dl_dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align(dl_dot, LV_ALIGN_TOP_LEFT, 2, 3);

    lv_obj_t *dl_txt = lv_label_create(card);
    lv_obj_set_style_text_font(dl_txt, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(dl_txt, lv_color_hex(COL_TEXT_MUTED), 0);
    lv_label_set_text(dl_txt, "DL");
    lv_obj_align_to(dl_txt, dl_dot, LV_ALIGN_OUT_RIGHT_MID, 5, 0);

    lv_obj_t *ul_dot = lv_obj_create(card);
    lv_obj_set_size(ul_dot, 8, 8);
    lv_obj_set_style_radius(ul_dot, LV_RADIUS_CIRCLE, 0);
    lv_obj_set_style_bg_color(ul_dot, lv_color_hex(COL_AMBER), 0);
    lv_obj_set_style_border_width(ul_dot, 0, 0);
    lv_obj_remove_flag(ul_dot, LV_OBJ_FLAG_SCROLLABLE);
    lv_obj_align_to(ul_dot, dl_txt, LV_ALIGN_OUT_RIGHT_MID, 12, 0);

    lv_obj_t *ul_txt = lv_label_create(card);
    lv_obj_set_style_text_font(ul_txt, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(ul_txt, lv_color_hex(COL_TEXT_MUTED), 0);
    lv_label_set_text(ul_txt, "UL");
    lv_obj_align_to(ul_txt, ul_dot, LV_ALIGN_OUT_RIGHT_MID, 5, 0);

    // 卡片头部右侧：动态峰值刻度（固定宽防重绘残影）
    d_peak = lv_label_create(card);
    lv_obj_set_width(d_peak, 124);
    lv_obj_set_style_text_align(d_peak, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(d_peak, &lv_font_montserrat_12, 0);
    lv_obj_set_style_text_color(d_peak, lv_color_hex(COL_TEXT_DIM), 0);
    lv_label_set_text(d_peak, "max 200 KB/s");
    lv_obj_align(d_peak, LV_ALIGN_TOP_RIGHT, -2, 0);

    // 卡片内折线图：仅绘制 DL & UL，透明背景 + 3 条淡灰横线
    d_chart = lv_chart_create(card);
    lv_obj_set_size(d_chart, 276, 82);
    lv_obj_align(d_chart, LV_ALIGN_BOTTOM_MID, 0, 0);
    lv_chart_set_type(d_chart, LV_CHART_TYPE_LINE);
    lv_chart_set_point_count(d_chart, 50);
    lv_chart_set_div_line_count(d_chart, 3, 0);
    lv_chart_set_range(d_chart, LV_CHART_AXIS_PRIMARY_Y, 0, 200);
    lv_obj_set_style_bg_opa(d_chart, LV_OPA_TRANSP, 0);
    lv_obj_set_style_border_width(d_chart, 0, 0);
    lv_obj_set_style_pad_all(d_chart, 0, 0);
    lv_obj_set_style_line_color(d_chart, lv_color_hex(COL_CHART_DIV), LV_PART_MAIN);
    lv_obj_set_style_line_width(d_chart, 2, LV_PART_ITEMS);
    lv_obj_set_style_size(d_chart, 0, 0, LV_PART_INDICATOR);
    d_dl = lv_chart_add_series(d_chart, lv_color_hex(COL_GREEN), LV_CHART_AXIS_PRIMARY_Y);
    d_ul = lv_chart_add_series(d_chart, lv_color_hex(COL_AMBER), LV_CHART_AXIS_PRIMARY_Y);

    // 4. 底部实时速率条 (y=350, width 240, Montserrat 14)
    d_speed = lv_label_create(s_dash);
    lv_obj_set_width(d_speed, 240);
    lv_obj_set_style_text_align(d_speed, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(d_speed, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(d_speed, lv_color_hex(COL_TEXT_LIGHT), 0);
    lv_obj_align(d_speed, LV_ALIGN_TOP_MID, 0, 350);
    lv_label_set_text(d_speed, "DL 0  UL 0 KB/s");

    // 5. 页码点 (page 1 高亮)
    make_page_dots(s_dash, 1);
}

// 取整到友好刻度（动态 Y 轴用），避免轴抖
static int nice_top(long v)
{
    static const int steps[] = {40, 60, 100, 150, 200, 300, 500, 800, 1200, 2000, 3500, 6000, 10000, 20000};
    for (unsigned i = 0; i < sizeof steps / sizeof steps[0]; i++)
        if (v <= steps[i]) return steps[i];
    return steps[sizeof steps / sizeof steps[0] - 1];
}

static void dash_update(lv_timer_t *t)
{
    (void)t;
    if (lv_screen_active() != s_dash) return;            // 只在仪表盘屏更新

    // 顶部状态胶囊（运营商 · 频段 · PCI · 温度）
    if (g_stat.pci[0]) {
        lv_label_set_text_fmt(d_pill_lbl, "%s B%s P%s %dC",
                              mood_isp_name(),
                              g_stat.band[0] ? g_stat.band : "-",
                              g_stat.pci, g_stat.temp);
    } else {
        lv_label_set_text_fmt(d_pill_lbl, "%s B%s %dC",
                              mood_isp_name(),
                              g_stat.band[0] ? g_stat.band : "-",
                              g_stat.temp);
    }

    // RSRP 弧表 + 动态色
    int rsrp_arc = clamp_i(g_stat.rsrp, RSRP_ARC_MIN, RSRP_ARC_MAX);
    lv_color_t rc = g_stat.rsrp >= -90  ? lv_color_hex(COL_GREEN)
                  : g_stat.rsrp >= -105 ? lv_color_hex(COL_AMBER)
                                        : lv_color_hex(COL_RED);
    lv_arc_set_value(d_ra, rsrp_arc);
    lv_obj_set_style_arc_color(d_ra, rc, LV_PART_INDICATOR);
    lv_label_set_text_fmt(d_rl, "%d", g_stat.rsrp);
    lv_obj_invalidate(d_ra);

    // SINR 弧表 + 动态色
    int sinr_arc = clamp_i(g_stat.sinr, SINR_ARC_MIN, SINR_ARC_MAX);
    lv_color_t sc = g_stat.sinr >= 13 ? lv_color_hex(COL_CYAN)
                  : g_stat.sinr >= 5  ? lv_color_hex(COL_GREEN)
                  : g_stat.sinr >= 0  ? lv_color_hex(COL_AMBER)
                                      : lv_color_hex(COL_RED);
    lv_arc_set_value(d_sa, sinr_arc);
    lv_obj_set_style_arc_color(d_sa, sc, LV_PART_INDICATOR);
    lv_label_set_text_fmt(d_sl, "%d", g_stat.sinr);
    lv_obj_invalidate(d_sa);

    // 吞吐图表（DL & UL）
    long dl = g_stat.dl / 1000, ul = g_stat.ul / 1000;
    lv_chart_set_next_value(d_chart, d_dl, (int32_t)dl);
    lv_chart_set_next_value(d_chart, d_ul, (int32_t)ul);

    int32_t *pdl = lv_chart_get_y_array(d_chart, d_dl);
    int32_t *pul = lv_chart_get_y_array(d_chart, d_ul);
    long mx = 0;
    for (int i = 0; i < 50; i++) {
        if (pdl[i] != LV_CHART_POINT_NONE && pdl[i] > mx) mx = pdl[i];
        if (pul[i] != LV_CHART_POINT_NONE && pul[i] > mx) mx = pul[i];
    }
    int top = nice_top(mx + mx / 4);
    lv_chart_set_range(d_chart, LV_CHART_AXIS_PRIMARY_Y, 0, top);
    lv_label_set_text_fmt(d_peak, "max %d KB/s", top);

    // 底部实时速率
    lv_label_set_text_fmt(d_speed, "DL %ld  UL %ld KB/s", dl, ul);
}

#if 0  // ── 按键诊断页（已确认两键可用，先注释收起；需要时改回 1 + 恢复 lvgl_init/main 里的调用）──
#include "buttons.h"
static lv_obj_t *s_test, *t_boot, *t_pek;
static void test_timer(lv_timer_t *t)
{
    (void)t;
    if (lv_screen_active() != s_test) return;
    lv_label_set_text_fmt(t_boot, "BOOT (GPIO0)\nlevel=%d  %s\npress count=%d",
                          g_boot_level, g_boot_level ? "released" : "PRESSED", g_boot_clicks);
    lv_label_set_text_fmt(t_pek, "AXP PEK  PWR clicks=%d\nnow  %02X %02X %02X\nseen %02X %02X %02X",
                          g_pwr_clicks, g_pek_now[0], g_pek_now[1], g_pek_now[2],
                          g_pek_seen[0], g_pek_seen[1], g_pek_seen[2]);
}

static void build_test(void)
{
    s_test = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_test, lv_color_black(), 0);
    lv_obj_set_style_text_color(s_test, lv_color_white(), 0);

    lv_obj_t *title = lv_label_create(s_test);
    lv_label_set_text(title, "Button Test");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 40);

    t_boot = lv_label_create(s_test);
    lv_obj_set_width(t_boot, 360);
    lv_obj_set_style_text_align(t_boot, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(t_boot, LV_ALIGN_CENTER, 0, -50);
    lv_label_set_text(t_boot, "BOOT (GPIO0)\n...");

    t_pek = lv_label_create(s_test);
    lv_obj_set_width(t_pek, 360);
    lv_obj_set_style_text_align(t_pek, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_align(t_pek, LV_ALIGN_CENTER, 0, 60);
    lv_label_set_text(t_pek, "AXP PEK IRQ\n...");

    lv_obj_t *hint = lv_label_create(s_test);
    lv_obj_set_width(hint, 380);
    lv_obj_set_style_text_align(hint, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_color(hint, lv_color_hex(0x808080), 0);
    lv_obj_align(hint, LV_ALIGN_BOTTOM_MID, 0, -24);
    lv_label_set_text(hint, "BOOT=next page   PWR=home");
}
#endif  // 按键诊断页

static void wifi_timer(lv_timer_t *t)
{
    (void)t;
    if (lv_screen_active() != s_settings) return;
    char ssid[40], ip[20];
    int rssi;
    net_info(ssid, sizeof ssid, ip, sizeof ip, &rssi);
    lv_label_set_text_fmt(s_wifi, "WiFi: %s\nIP: %s\nRSSI: %d dBm\nFW " FW_VER_FMT,
                          ssid[0] ? ssid : "-", ip[0] ? ip : "-", rssi, FW_VER_ARGS);
}

static void build_settings(void)
{
    s_settings = lv_obj_create(NULL);
    lv_obj_set_style_bg_color(s_settings, lv_color_black(), 0);
    lv_obj_set_style_text_color(s_settings, lv_color_white(), 0);
    lv_obj_remove_flag(s_settings, LV_OBJ_FLAG_SCROLLABLE);

    // 1. 标题 (y=34, Montserrat 20)
    lv_obj_t *title = lv_label_create(s_settings);
    lv_obj_set_style_text_font(title, &lv_font_montserrat_20, 0);
    lv_obj_set_style_text_color(title, lv_color_white(), 0);
    lv_label_set_text(title, "Settings");
    lv_obj_align(title, LV_ALIGN_TOP_MID, 0, 34);

    // 2. 亮度卡片 (y=76, 310×90, radius 14)
    lv_obj_t *bcard = make_card(s_settings, 310, 90, 76, 14);

    lv_obj_t *bl = lv_label_create(bcard);
    lv_obj_set_style_text_font(bl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(bl, lv_color_hex(COL_TEXT_LIGHT), 0);
    lv_label_set_text(bl, "Brightness");
    lv_obj_align(bl, LV_ALIGN_TOP_LEFT, 4, 0);

    s_bright_val = lv_label_create(bcard);
    lv_obj_set_width(s_bright_val, 56);
    lv_obj_set_style_text_align(s_bright_val, LV_TEXT_ALIGN_RIGHT, 0);
    lv_obj_set_style_text_font(s_bright_val, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_bright_val, lv_color_hex(COL_CYAN), 0);
    lv_label_set_text_fmt(s_bright_val, "%d%%", g_user_bright);
    lv_obj_align(s_bright_val, LV_ALIGN_TOP_RIGHT, -4, 0);

    s_bright_slider = lv_slider_create(bcard);
    lv_obj_set_size(s_bright_slider, 270, 8);
    lv_slider_set_range(s_bright_slider, 5, 100);
    lv_slider_set_value(s_bright_slider, g_user_bright, LV_ANIM_OFF);
    lv_obj_align(s_bright_slider, LV_ALIGN_BOTTOM_MID, 0, -6);
    lv_obj_set_style_bg_color(s_bright_slider, lv_color_hex(COL_BD_PILL), LV_PART_MAIN);
    lv_obj_set_style_bg_opa(s_bright_slider, LV_OPA_COVER, LV_PART_MAIN);
    lv_obj_set_style_radius(s_bright_slider, 4, LV_PART_MAIN);
    lv_obj_set_style_bg_color(s_bright_slider, lv_color_hex(COL_CYAN), LV_PART_INDICATOR);
    lv_obj_set_style_radius(s_bright_slider, 4, LV_PART_INDICATOR);
    lv_obj_set_style_bg_color(s_bright_slider, lv_color_white(), LV_PART_KNOB);
    lv_obj_set_style_radius(s_bright_slider, LV_RADIUS_CIRCLE, LV_PART_KNOB);
    lv_obj_set_style_pad_all(s_bright_slider, 5, LV_PART_KNOB);
    lv_obj_set_style_shadow_width(s_bright_slider, 0, LV_PART_KNOB);
    lv_obj_add_event_cb(s_bright_slider, slider_cb, LV_EVENT_VALUE_CHANGED, NULL);

    // 3. 操作按钮行 (y=180): Badge (98×42) + Cyn Mode (108×42) + Home (92×42)
    lv_obj_t *btn = lv_button_create(s_settings);
    lv_obj_set_size(btn, 98, 42);
    lv_obj_align(btn, LV_ALIGN_TOP_MID, -108, 180);
    lv_obj_set_style_radius(btn, 21, 0);
    lv_obj_set_style_bg_color(btn, lv_color_hex(COL_BTN_SEC_BG), 0);
    lv_obj_set_style_bg_opa(btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_color(btn, lv_color_hex(COL_BTN_SEC_BD), 0);
    lv_obj_set_style_border_width(btn, 1, 0);
    lv_obj_set_style_shadow_width(btn, 0, 0);
    lv_obj_set_style_pad_all(btn, 0, 0);
    s_refresh_lbl = lv_label_create(btn);
    lv_obj_set_width(s_refresh_lbl, 88);
    lv_obj_set_style_text_align(s_refresh_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_refresh_lbl, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_refresh_lbl, lv_color_hex(COL_TEXT_LIGHT), 0);
    lv_label_set_text(s_refresh_lbl, "Badge");
    lv_obj_center(s_refresh_lbl);
    lv_obj_add_event_cb(btn, refresh_cb, LV_EVENT_CLICKED, NULL);

    s_cyn_btn = lv_button_create(s_settings);
    lv_obj_set_size(s_cyn_btn, 108, 42);
    lv_obj_align(s_cyn_btn, LV_ALIGN_TOP_MID, 0, 180);
    lv_obj_set_style_radius(s_cyn_btn, 21, 0);
    lv_obj_set_style_bg_opa(s_cyn_btn, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(s_cyn_btn, 1, 0);
    lv_obj_set_style_shadow_width(s_cyn_btn, 0, 0);
    lv_obj_set_style_pad_all(s_cyn_btn, 0, 0);
    s_cyn_lbl = lv_label_create(s_cyn_btn);
    lv_obj_set_width(s_cyn_lbl, 96);
    lv_obj_set_style_text_align(s_cyn_lbl, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_cyn_lbl, &lv_font_montserrat_14, 0);
    lv_obj_center(s_cyn_lbl);
    cyn_sync_style();
    lv_obj_add_event_cb(s_cyn_btn, cyn_cb, LV_EVENT_CLICKED, NULL);

    lv_obj_t *back = lv_button_create(s_settings);
    lv_obj_set_size(back, 92, 42);
    lv_obj_align(back, LV_ALIGN_TOP_MID, 105, 180);
    lv_obj_set_style_radius(back, 21, 0);
    lv_obj_set_style_bg_color(back, lv_color_hex(COL_BTN_PRI_BG), 0);
    lv_obj_set_style_bg_opa(back, LV_OPA_COVER, 0);
    lv_obj_set_style_border_width(back, 0, 0);
    lv_obj_set_style_shadow_width(back, 0, 0);
    lv_obj_set_style_pad_all(back, 0, 0);
    lv_obj_t *bk = lv_label_create(back);
    lv_obj_set_style_text_font(bk, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(bk, lv_color_white(), 0);
    lv_label_set_text(bk, "Home");
    lv_obj_center(bk);
    lv_obj_add_event_cb(back, back_cb, LV_EVENT_CLICKED, NULL);

    // 4. 系统信息卡片 (y=240, 290×124, radius 14)
    lv_obj_t *icard = make_card(s_settings, 290, 124, 240, 12);
    s_wifi = lv_label_create(icard);
    lv_obj_set_width(s_wifi, 266);
    lv_obj_set_style_text_align(s_wifi, LV_TEXT_ALIGN_CENTER, 0);
    lv_obj_set_style_text_font(s_wifi, &lv_font_montserrat_14, 0);
    lv_obj_set_style_text_color(s_wifi, lv_color_hex(COL_TEXT_LIGHT), 0);
    lv_obj_set_style_text_line_space(s_wifi, 4, 0);
    lv_label_set_text_fmt(s_wifi, "WiFi: ...\nIP: ...\nRSSI: -- dBm\nFW " FW_VER_FMT, FW_VER_ARGS);
    lv_obj_center(s_wifi);

    // 5. 页码点 (page 3 高亮)
    make_page_dots(s_settings, 3);
}

void lvgl_init(void)
{
    lv_init();
    lv_tick_set_cb(tick_cb);

    lv_display_t *disp = lv_display_create(LCD_W, LCD_H);
    lv_display_set_color_format(disp, LV_COLOR_FORMAT_RGB565_SWAPPED);
    const size_t px = (size_t)LCD_W * 60;
    void *buf = heap_caps_malloc(px * 2, MALLOC_CAP_SPIRAM);
    lv_display_set_buffers(disp, buf, NULL, px * 2, LV_DISPLAY_RENDER_MODE_PARTIAL);
    lv_display_set_flush_cb(disp, flush_cb);

    lv_indev_t *indev = lv_indev_create();
    lv_indev_set_type(indev, LV_INDEV_TYPE_POINTER);
    lv_indev_set_read_cb(indev, indev_cb);

    build_dash();
    build_settings();
    lv_timer_create(dash_update, 1000, NULL);
    lv_timer_create(wifi_timer, 2000, NULL);
}

void lvgl_show_dash(void)
{
    lv_screen_load(s_dash);
    lv_obj_invalidate(s_dash);
}

void lvgl_show_settings(void)
{
    if (s_refresh_timer) {
        lv_timer_delete(s_refresh_timer);
        s_refresh_timer = NULL;
    }
    if (s_refresh_lbl) lv_label_set_text(s_refresh_lbl, "Badge");
    if (s_bright_slider) lv_slider_set_value(s_bright_slider, g_user_bright, LV_ANIM_OFF);
    if (s_bright_val) lv_label_set_text_fmt(s_bright_val, "%d%%", g_user_bright);
    lv_screen_load(s_settings);
    wifi_timer(NULL);
    lv_obj_invalidate(s_settings);
}

void lvgl_touch_enabled(bool enabled) { s_touch_enabled = enabled; }
void lvgl_tick(void)                  { lv_timer_handler(); }
