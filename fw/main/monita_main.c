// 模拟太 · Monita 固件（日常昵称「小圆脸」）
// 名字取自《逆转裁判》希月心音的 モニ太——情绪随状态变、会替主人说心里话的胸挂小屏。
// 这里只剩编排：起各模块 + 渲染主循环（动画状态机 + 翻页手势）。细节在各 .c 模块。
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <stdbool.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_random.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs_flash.h"
#include "display.h"             // 显示层：display_init/face/bubble/battery/stats
#include "i2c_bus.h"             // 共享 I2C 总线（电量 + 触摸）
#include "power.h"               // AXP2101 电量（g_batt / g_charging / power_read）
#include "touch.h"               // CST9217 触摸（g_touched / g_tx / g_ty / touch_task）
#include "imu.h"                 // QMI8658 IMU（重力倾斜 → 眼神）
#include "net.h"                 // wifi_start / poll_task / g_net
#include "ota.h"                 // ota_task（OTA 自更新）
#include "mood.h"                // 情绪模型 + MOODS + 共享情绪状态
#include "buttons.h"             // BOOT(GPIO0)/PWR(PEK) 硬件按键
#include "version.h"             // FW_VERSION
#include "lvgl_ui.h"             // LVGL 设置页（本分支）

static const char *TAG = "monita";

#define BADGE_URL "http://192.168.2.254/badge.m8g"   // 电子吧唧（mkbadge.py 烤好的 .m8g：静态/GIF）
#define MEDIA_TIMEOUT_MS 45000                        // 媒体页停留上限（烧屏保护，自动回脸）
#define BRIGHT_NORMAL 70                              // 常态亮度（省电，原来 100）
#define BRIGHT_SLEEPY 28                              // sleepy 时再暗
#define TOUCH_UNLOCK_MS 15000                         // 包挂防误触：按键解锁触摸的有效时间
#define TOUCH_HINT_MS 2600                             // 锁触摸时碰屏，提示气泡显示多久
#define TOUCH_HINT_TEXT "按 BOOT 解锁触摸"
#define TOUCH_MOTION_BLOCK_MS 900                      // 持续晃动后短暂屏蔽翻页/LVGL
#define TOUCH_MOTION_CONFIRM_MS 180                    // 单次拿起不立刻锁，需连续运动确认
#define TOUCH_MOTION_G_THR 0.08f                       // 加速度偏离 1g 的运动阈值
#define TOUCH_MOTION_DELTA_THR 0.12f                   // 重力向量变化阈值，覆盖慢速摆动/翻转
#define SHAKE_STRONG_G_THR 0.55f                       // 摇一摇强峰值阈值
#define SHAKE_RELEASE_G_THR 0.28f                      // 回落到此阈值以下才允许计算下一次峰
#define SHAKE_WINDOW_MS 700                            // 两次强峰需落在这个窗口里
#define SHAKE_MIN_GAP_MS 120                           // 两次强峰的最小间隔，过滤单次拿起冲击

static inline float frand(void) { return (float)esp_random() / (float)UINT32_MAX; }

// ── 电子吧唧异步拉取状态机（不阻塞主循环，下载中可随时按键/轻点翻走）──
typedef enum { BADGE_IDLE = 0, BADGE_LOADING, BADGE_READY, BADGE_ERR } badge_state_t;
static volatile badge_state_t s_badge_state   = BADGE_IDLE;
static volatile bool          s_badge_discard = false;
static uint8_t               *s_badge_buf     = NULL;
static int                    s_badge_w = 0, s_badge_h = 0, s_badge_nf = 0;
static char                   s_badge_err[32] = "";

static void badge_fetch_task(void *arg)
{
    (void)arg;
    uint8_t *buf = NULL;
    int n = net_fetch(BADGE_URL, &buf);
    if (s_badge_discard) {
        if (buf) free(buf);
        s_badge_discard = false;
        s_badge_state = BADGE_IDLE;
        vTaskDelete(NULL);
        return;
    }
    if (n > 16 && buf && buf[0] == 'M' && buf[1] == '8' && buf[2] == 'G' && buf[3] == '1') {
        int w = buf[4] | (buf[5] << 8), h = buf[6] | (buf[7] << 8), nf = buf[8] | (buf[9] << 8);
        long need = 12 + (long)nf * (2 + (long)w * h * 2);
        if (w > 0 && h > 0 && w <= LCD_W && h <= LCD_H && nf > 0 && need <= n) {
            s_badge_buf = buf; s_badge_w = w; s_badge_h = h; s_badge_nf = nf;
            __sync_synchronize();
            s_badge_state = BADGE_READY;
        } else {
            free(buf);
            strcpy(s_badge_err, "吧唧格式不符");
            __sync_synchronize();
            s_badge_state = BADGE_ERR;
        }
    } else {
        if (buf) free(buf);
        strcpy(s_badge_err, "没找到 badge.m8g");
        __sync_synchronize();
        s_badge_state = BADGE_ERR;
    }
    vTaskDelete(NULL);
}

static void badge_start_fetch(void)
{
    if (s_badge_state == BADGE_LOADING || s_badge_state == BADGE_READY) return;
    s_badge_discard = false;
    s_badge_state = BADGE_LOADING;
    if (xTaskCreate(badge_fetch_task, "badge", 6144, NULL, 3, NULL) != pdPASS) {
        strcpy(s_badge_err, "内存不足");
        s_badge_state = BADGE_ERR;
    }
}

static void badge_invalidate(void)
{
    if (s_badge_state == BADGE_LOADING) {
        s_badge_discard = true;
    } else {
        if (s_badge_buf) { free(s_badge_buf); s_badge_buf = NULL; }
        s_badge_w = 0; s_badge_h = 0; s_badge_nf = 0;
        s_badge_state = BADGE_IDLE;
    }
}

static inline float ease_out_back(float x)
{
    const float c1 = 1.70158f, c3 = c1 + 1.0f;
    float xm = x - 1.0f;
    return 1.0f + c3 * xm * xm * xm + c1 * xm * xm;
}

static inline float ease_in_out_cubic(float x)
{
    if (x < 0.5f) return 4.0f * x * x * x;
    float f = -2.0f * x + 2.0f;
    return 1.0f - (f * f * f) * 0.5f;
}

static void render_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "模拟太 booting (Core %d)", xPortGetCoreID());
    if (!display_init()) { ESP_LOGE(TAG, "显示初始化失败"); vTaskDelete(NULL); return; }
    display_brightness(BRIGHT_NORMAL);

    // 科幻 AMOLED 开机动画（2.1s：雷达波纹 → 眼睛从细缝睁开眨眼 → 腮红柔和淡入）
    int64_t boot_t0 = esp_timer_get_time();
    while (true) {
        float el = (float)(esp_timer_get_time() - boot_t0) / 1000000.0f;
        if (el >= 2.10f) break;
        display_boot_frame(el);
        vTaskDelay(1);
    }
    // 结束时外环与文字已自然淡出到纯黑，不再 display_clear() 避免眼睛黑闪一下
    display_bubble(MOODS[M_HAPPY].bubble);

    i2c_bus_init();             // 共享 I2C 总线（电量 + 触摸）
    power_init();               // 电源管理芯片（AXP2101，后台读电量）
    power_read();
    touch_init();               // 触摸（摸摸头）
    buttons_init();             // 硬件按键（BOOT/PWR），需在 power_init 之后
    imu_init();                 // QMI8658 IMU（重力倾斜）
    lvgl_init();                // LVGL（设置页用，分时复用面板）

    // 联网 + 轮询 face.json + OTA 自更新
    esp_err_t nr = nvs_flash_init();
    if (nr == ESP_ERR_NVS_NO_FREE_PAGES || nr == ESP_ERR_NVS_NEW_VERSION_FOUND) { nvs_flash_erase(); nvs_flash_init(); }
    wifi_start();
    xTaskCreate(poll_task,  "poll",  8192, NULL, 4, NULL);
    xTaskCreate(ota_task,   "ota",   8192, NULL, 3, NULL);
    xTaskCreate(touch_task, "touch", 4096, NULL, 5, NULL);   // 触摸读取（高优先级，响应快）
    ESP_LOGI(TAG, "固件版本 " FW_VER_FMT, FW_VER_ARGS);

    int   t = 0;
    char  shown_bub[64] = {1, 0};               // 已显示的气泡文本（首帧强制画）
    int   shown_bstate = -99;
    float pet = 0.0f;                          // 摸摸头愉悦度
    int   next_blink = 50; float blink = 0.0f;
    int   next_gaze = 80, gaze_hold = 0; float gx = 0.0f, gaze_target = 0.0f;
    float tilt = 0.0f;                          // 重力倾斜(IMU)→眼神横偏，低通平滑
    bool  moving_prev = false; TickType_t shake_cd = 0;   // 运动检测（唤醒/摇一摇）
    TickType_t shake_window_until = 0, shake_first_t = 0;
    bool shake_peak_latched = false;

    // 翻页 + 手势：快速轻点=翻页，长按≥300ms/滑动=摸头（区分开）
    int   page = 0;                             // 0=脸 1=仪表盘 2=媒体页 3=设置（按键测试页已注释）
    bool  page_dirty = false;
    int   boot_seen = g_boot_clicks, pwr_seen = g_pwr_clicks;   // 硬件键边沿消费基准
    bool  was_touch = false, moved = false, ignore_touch_until_release = false;
    bool  touch_started_unlocked = false;
    TickType_t down_t = 0; int down_x = 0, down_y = 0;
    TickType_t touch_unlock_until = 0, touch_hint_until = 0, touch_motion_block_until = 0, touch_motion_since = 0;
    bool touch_hint_active = false;
    bool touch_motion_seeded = false;
    float touch_motion_ax = 0.0f, touch_motion_ay = 0.0f, touch_motion_az = 1.0f;
    TickType_t media_t0 = 0;
    int media_fi = 0, media_shown = -1, media_dots = -1;  // 媒体页(.m8g)播放状态
    TickType_t media_next = 0;

    // 省电：按需渲染（画面没真变化就不重画）+ 亮度
    const mood_t *last_m = NULL;
    int last_by = 0, last_gx = 0, last_ok = 0, last_sw = -2, last_tr = -2, last_roll_q = 0;
    int cur_bright = BRIGHT_NORMAL;
    bool anim_seeded = false;
    float anim_hw = 38.0f, anim_hh = 52.0f, anim_glow = 26.0f;
    float anim_gr = 0.78f, anim_gg = 0.92f, anim_gb = 1.00f;
    float anim_blush = 1.0f;

    // 360° 指南针式重力自平衡（始终保持脑袋朝上；平放桌面自动锁角防乱转）
    bool  roll_cal = false;
    float roll_ax_sign = 1.0f;
    float roll_target = 0.0f, face_roll = 0.0f;

    // NOMI 风待机微动作（wink / 好奇歪头大小眼 / 双连眨 / 东张西望 / 开心小弹跳）
    enum { ACT_NONE = 0, ACT_WINK, ACT_CURIOUS, ACT_DBL_BLINK, ACT_PEEK, ACT_BOUNCE };
    int        nomi_act = ACT_NONE, nomi_dir = 1;
    int64_t    nomi_t0_us = 0;
    TickType_t nomi_next = xTaskGetTickCount() + pdMS_TO_TICKS(5000); // 开机 5s 首次俏皮一下

    // Cyn (Absolute Solver) 模式状态：旋转求解器 + 机械歪脖 + 故障闪现 + 旁白台词
    float      cyn_angle = 0.0f, cyn_tilt = 0.0f, cyn_tilt_tgt = 0.24f;
    TickType_t cyn_next_tilt = 0, cyn_next_glitch = 0, cyn_glitch_until = 0, cyn_x_until = 0, cyn_next_bub = 0;
    int        cyn_bub_idx = 0;
    int64_t    cyn_last_us = esp_timer_get_time();
    static const char *const CYN_BUBS[] = { "Giggle.", "CALLBACK PING", "[NULL]", "ADMIN: CYN", "Light sip." };

    // 自主 2.5D 正面弧形全息台 + 哆啦A梦圆手 + 弹性展开页（开机 12s 首次演示，之后每 45~75s）
    bool       holo_active = false;
    int64_t    holo_t0_us  = 0;
    TickType_t holo_next   = xTaskGetTickCount() + pdMS_TO_TICKS(12000);
    int        holo_sec_a  = 0, holo_sec_b = 1;
    float      holo_tglow[4] = {0, 0, 0, 0};
    int        holo_card_key = -1;
    float      holo_card_open = 0.0f, holo_card_fx = 233.0f, holo_card_fy = 352.0f;
    float      holo_eye_dx = 0.0f, holo_eye_dy = 0.0f, holo_eye_lift = 0.0f;

    // 被摸态合成表情（∩ 弯眼 + 强腮红 + 暖粉光晕）
    static const mood_t PET_LO = {"pet", EYE_HAPPY, 46, 32, 26, 1.00f, 0.68f, 0.82f, 1.0f, false, false, true, false, false, "好舒服~"};
    static const mood_t PET_HI = {"pet", EYE_HAPPY, 48, 30, 28, 1.00f, 0.68f, 0.82f, 1.0f, false, false, true, false, false, "再摸摸~"};

    TickType_t last_btn_poll = 0, last_imu_poll = 0;
    bool imu_valid = false;
    float imu_ax = 0.0f, imu_ay = 0.0f, imu_az = 1.0f;

    while (true) {
        // ── 硬件按键（AXP PEK 硬件锁存，25ms 轮询不丢键且省 >90% I2C 开销）──
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(now - last_btn_poll) >= (int32_t)pdMS_TO_TICKS(25)) {
            buttons_poll();
            last_btn_poll = now;
        }
        bool raw_touch = g_touched;

        // ── IMU 合并单次读取（10ms 节流匹配 125Hz ODR，motion 与 tilt/shake 复用同一份采样）──
        bool imu_fresh = false;
        if (g_imu_ok && (int32_t)(now - last_imu_poll) >= (int32_t)pdMS_TO_TICKS(10)) {
            last_imu_poll = now;
            if (imu_read(&imu_ax, &imu_ay, &imu_az)) { imu_valid = true; imu_fresh = true; }
        }

        // 包挂防误触补强：连续晃动才短暂屏蔽翻页/LVGL，单次拿起不过度打断。
        if (imu_fresh) {
            float tax = imu_ax, tay = imu_ay, taz = imu_az;
            float amag = sqrtf(tax * tax + tay * tay + taz * taz);
            float g_motion = fabsf(amag - 1.0f);
            float vec_motion = touch_motion_seeded
                ? sqrtf((tax - touch_motion_ax) * (tax - touch_motion_ax) +
                        (tay - touch_motion_ay) * (tay - touch_motion_ay) +
                        (taz - touch_motion_az) * (taz - touch_motion_az))
                : 0.0f;
            bool motion = touch_motion_seeded &&
                          (g_motion > TOUCH_MOTION_G_THR || vec_motion > TOUCH_MOTION_DELTA_THR);
            if (motion) {
                if (touch_motion_since == 0) touch_motion_since = now;
                else if ((int32_t)(now - touch_motion_since) >= (int32_t)pdMS_TO_TICKS(TOUCH_MOTION_CONFIRM_MS)) {
                    touch_motion_block_until = now + pdMS_TO_TICKS(TOUCH_MOTION_BLOCK_MS);
                }
            } else {
                touch_motion_since = 0;
            }
            touch_motion_ax = tax; touch_motion_ay = tay; touch_motion_az = taz;
            touch_motion_seeded = true;
        }

        bool was_unlocked = ((int32_t)(now - touch_unlock_until) < 0);
        if (g_pwr_clicks != pwr_seen) {                 // PWR → 回脸
            pwr_seen = g_pwr_clicks;
            touch_unlock_until = now + pdMS_TO_TICKS(TOUCH_UNLOCK_MS);
            touch_hint_active = false;
            if (raw_touch) ignore_touch_until_release = true;
            if (page != 0) { page = 0; page_dirty = true; pet = 0.0f; }
        }
        if (g_boot_clicks != boot_seen) {               // BOOT → 下一页
            boot_seen = g_boot_clicks;
            touch_unlock_until = now + pdMS_TO_TICKS(TOUCH_UNLOCK_MS);
            touch_hint_active = false;
            if (raw_touch) ignore_touch_until_release = true;
            if (was_unlocked) {
                page = (page + 1) % 4;
                page_dirty = true; pet = 0.0f;
            }
        }
        bool touch_window_open = ((int32_t)(now - touch_unlock_until) < 0);
        bool touch_motion_blocked = ((int32_t)(now - touch_motion_block_until) < 0);
        bool locked_face_pet = !touch_window_open && page == 0;
        if (touch_motion_blocked && raw_touch && !locked_face_pet) ignore_touch_until_release = true;
        bool touch_unlocked = touch_window_open && !touch_motion_blocked;
        lvgl_touch_enabled(touch_unlocked);

        // ── 触摸手势：轻点翻页 vs 长按摸头 ──
        // 锁触摸只锁翻页/LVGL；脸页仍允许长按/蹭屏摸头。轻点锁定脸页只提示解锁。
        if (!raw_touch) ignore_touch_until_release = false;
        bool tnow = (touch_unlocked || locked_face_pet) && raw_touch && !ignore_touch_until_release;
        if (tnow && !was_touch) {
            down_t = xTaskGetTickCount(); down_x = g_tx; down_y = g_ty; moved = false;
            touch_started_unlocked = touch_unlocked;
        }
        if (tnow && (abs(g_tx - down_x) > 40 || abs(g_ty - down_y) > 40)) moved = true;
        if (!tnow && was_touch) {                          // 松手
            bool tap = !moved && (xTaskGetTickCount() - down_t) < pdMS_TO_TICKS(300);
            if (touch_started_unlocked && page != 3 && tap) { // 设置页交给 LVGL；其余轻点翻页
                page = (page + 1) % 4;                      // 脸→仪表盘→吧唧→设置→脸
                page_dirty = true;
                pet = 0.0f;                                 // 翻页不算摸头
            } else if (!touch_started_unlocked && page == 0 && tap) {
                touch_hint_until = now + pdMS_TO_TICKS(TOUCH_HINT_MS);
                touch_hint_active = true;
                display_bubble(TOUCH_HINT_TEXT);
                strncpy(shown_bub, TOUCH_HINT_TEXT, sizeof shown_bub - 1);
                shown_bub[sizeof shown_bub - 1] = 0;
            }
        }
        was_touch = tnow;

        // 摸摸头：只有在脸页、且按住超过 300ms（非轻点）才累积愉悦
        bool holding = tnow && page == 0 && (xTaskGetTickCount() - down_t) >= pdMS_TO_TICKS(300);
        if (holding) touch_hint_active = false;
        if (holding) pet += 0.06f; else pet -= 0.025f;
        if (pet < 0.0f) pet = 0.0f; else if (pet > 1.3f) pet = 1.3f;
        const bool petting = pet > 0.18f;

        // ── 仪表盘（LVGL）：RSRP/SINR 弧表 + 吞吐曲线 + 信息条 ──
        if (page == 1) {
            if (page_dirty) {
                page_dirty = false;
                display_bubble(""); display_battery(-1, false);
                shown_bub[0] = 1; shown_bub[1] = 0; shown_bstate = -99;
                display_clear();
                lvgl_show_dash();
            }
            lvgl_tick();
            t++;
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }

        // ── 媒体页（电子吧唧）：异步后台拉 .m8g，不阻塞按键/触摸；停留超时自动回脸 ──
        if (page == 2) {
            if (page_dirty) {
                page_dirty = false;
                display_bubble(""); display_battery(-1, false);
                shown_bub[0] = 1; shown_bub[1] = 0; shown_bstate = -99;
                media_t0 = now;
                media_shown = -1; media_dots = -1;
                display_clear();
                if (s_badge_state == BADGE_IDLE || s_badge_state == BADGE_ERR) {
                    badge_start_fetch();
                }
            }
            badge_state_t bs = s_badge_state;
            if (bs == BADGE_READY && s_badge_buf && s_badge_nf > 0) {
                if (media_shown != BADGE_READY) {
                    media_shown = BADGE_READY;
                    media_fi = 0; media_next = now; media_t0 = now;
                }
                if ((int32_t)(now - media_next) >= 0) {
                    const uint8_t *fp = s_badge_buf + 12 + (size_t)media_fi * (2 + (size_t)s_badge_w * s_badge_h * 2);
                    int delay = fp[0] | (fp[1] << 8);
                    display_blit_fit(fp + 2, s_badge_w, s_badge_h);   // 放大铺满屏
                    media_next = now + pdMS_TO_TICKS(delay < 20 ? 20 : delay);
                    media_fi = (media_fi + 1) % s_badge_nf;
                }
            } else if (bs == BADGE_LOADING) {
                int dots = (t / 24) % 4;
                if (media_shown != BADGE_LOADING || dots != media_dots) {
                    static const char *const LOADING_MSG[4] = {
                        "载入吧唧", "载入吧唧.", "载入吧唧..", "载入吧唧..."
                    };
                    media_shown = BADGE_LOADING;
                    media_dots = dots;
                    display_message(LOADING_MSG[dots]);
                }
            } else if (bs == BADGE_ERR) {
                if (media_shown != BADGE_ERR) {
                    media_shown = BADGE_ERR;
                    display_message(s_badge_err[0] ? s_badge_err : "载入失败");
                }
            }
            if ((int32_t)(now - media_t0) > (int32_t)pdMS_TO_TICKS(MEDIA_TIMEOUT_MS)) {
                page = 0; page_dirty = true;               // 超时回脸
            }
            t++;
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }
#if 0   // ── 按键测试页（LVGL）：已注释收起；恢复时改回 1 并把 cycle 改回 %5、设置页移回 page 4 ──
        if (page == 3) {
            if (page_dirty) {
                page_dirty = false;
                display_bubble(""); display_battery(-1, false);
                shown_bub[0] = 1; shown_bub[1] = 0; shown_bstate = -99;
                display_clear();
                lvgl_show_test();
            }
            lvgl_tick();
            t++;
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }
#endif
        // ── 设置页（LVGL）：脸/数值/媒体仍裸渲染，这页交给 LVGL，分时复用面板 ──
        if (page == 3) {
            if (page_dirty) {
                page_dirty = false;
                display_bubble(""); display_battery(-1, false);
                shown_bub[0] = 1; shown_bub[1] = 0; shown_bstate = -99;
                display_clear();
                lvgl_show_settings();                       // 切到设置屏，标脏全屏
            }
            lvgl_tick();                                   // 驱动 LVGL 渲染 + 输入
            if (g_badge_refresh) { g_badge_refresh = false; badge_invalidate(); badge_start_fetch(); }
            if (g_lvgl_exit)     { g_lvgl_exit = false; page = 0; page_dirty = true; }
            t++;
            vTaskDelay(pdMS_TO_TICKS(15));
            continue;
        }

        // 离开媒体页/设置页：不释放，缓存留 PSRAM，下次进页秒开
        if (page_dirty) {
            display_clear(); page_dirty = false; last_m = NULL;
            holo_active = false;
        }  // 回脸：整屏清残留并强制重画一帧

        // 事件覆盖：poll 触发的临时表情（载波/制式/上线），TTL 内盖住稳态
        const bool evt = (g_evt_until != 0) &&
                         ((int32_t)(xTaskGetTickCount() - g_evt_until) < 0);
        const bool offline = !g_net;     // WiFi 连不上网关 → 挂了

        const mood_t *m = petting ? (pet > 0.75f ? &PET_HI : &PET_LO)
                        : offline ? &MOODS[M_OFFLINE]
                        : evt     ? &MOODS[g_evt_mood]
                                  : &MOODS[g_mood];

        // ── 自主 2.5D 弧形全息台调度（醒着/在线/非摸头/无提示时，每隔 45~75s 自己挥圆手看一圈）──
        bool holo_flush_clean = false;
        if (holo_active && (petting || offline || touch_hint_active || m == &MOODS[M_SLEEPY])) {
            holo_active = false;
            holo_card_key = -1; holo_card_open = 0.0f;
            holo_flush_clean = true; // 留着眼睛，单帧合成清掉下半全息残留（零黑闪）
            last_m = NULL; shown_bub[0] = 1; shown_bub[1] = 0;
        }
        if (!holo_active && !petting && !offline && !touch_hint_active && !evt &&
            m != &MOODS[M_SLEEPY] && (int32_t)(now - holo_next) >= 0) {
            holo_active = true;
            holo_t0_us = esp_timer_get_time();
            holo_sec_a = (int)(esp_random() % 4);
            holo_sec_b = (holo_sec_a + 1 + (int)(esp_random() % 3)) % 4;
            for (int i = 0; i < 4; i++) holo_tglow[i] = 0.0f;
            holo_card_key = -1; holo_card_open = 0.0f;
            power_read();
        }

        // 计算 2.5D 全息台 + 哆啦A梦圆手 + 弹性展开卡动画帧（共 5.85s）
        holo_deck_t hd = {0};
        hd.card_key = -1;
        hd.hand_sx = 1.0f; hd.hand_sy = 1.0f;
        hd.t = t;
        int want_key = -1, want_card = -1;
        float card_fx = 233.0f, card_fy = 352.0f;
        float tgt_eye_dx = gx + tilt, tgt_eye_dy = 0.0f, tgt_eye_lift = 0.0f;

        if (holo_active) {
            static const float TILE_U[4] = { -0.71f, -0.235f, 0.235f, 0.71f };
            float el = (float)(esp_timer_get_time() - holo_t0_us) / 1000000.0f;
            if (el >= 5.85f) {
                holo_active = false;
                holo_card_key = -1; holo_card_open = 0.0f;
                holo_next = now + pdMS_TO_TICKS(45000 + (int)(frand() * 30000));
                holo_flush_clean = true; // 留着眼睛，单帧合成清掉下半全息残留（零黑闪）
                last_m = NULL; shown_bub[0] = 1; shown_bub[1] = 0; shown_bstate = -99;
            } else if (el < 0.78f) {
                // 阶段 1：哆啦A梦圆手从左往右挥，过 32% 后全息台才紧跟着带弹性展开（延迟跟随）
                float u = el / 0.78f;
                float hu = -1.08f + ease_in_out_cubic(u) * 2.08f;
                float ou = (u - 0.32f) / 0.66f;
                if (ou < 0.0f) ou = 0.0f; else if (ou > 1.0f) ou = 1.0f;
                hd.open_amt = (ou > 0.0f) ? fminf(1.0f, ease_out_back(ou)) : 0.0f;
                hd.hand_x = 233.0f + hu * 156.0f;
                hd.hand_y = 352.0f + (1.0f - hu * hu) * 28.0f - 2.0f;
                hd.hand_sx = 1.14f; hd.hand_sy = 0.88f;
                hd.hand_alpha = (u < 0.14f) ? (u / 0.14f) : 1.0f;
                for (int i = 0; i < 10; i++) {
                    float tu = hu - (9 - i) * 0.085f;
                    if (tu >= -1.08f) {
                        hd.trail_x[hd.trail_n] = 233.0f + tu * 156.0f;
                        hd.trail_y[hd.trail_n] = 352.0f + (1.0f - tu * tu) * 28.0f - 2.0f;
                        hd.trail_n++;
                    }
                }
                tgt_eye_dx = hu * 14.0f;
                tgt_eye_dy = 6.0f * hd.open_amt;
                tgt_eye_lift = -46.0f * hd.open_amt;
            } else if (el < 2.90f) {
                // 阶段 2：跳跃滑到光砖 A → 压扁轻点出涟漪 → A 页面弹性展开到面前
                hd.open_amt = 1.0f;
                float tloc = el - 0.78f;
                float ut = TILE_U[holo_sec_a];
                float mu = tloc / 0.48f; if (mu > 1.0f) mu = 1.0f;
                float cu = 1.0f + (ut - 1.0f) * ease_in_out_cubic(mu);
                float hop = sinf(mu * 3.1415926f) * 20.0f;
                float tap_dip = 0.0f;
                if (tloc >= 0.48f && tloc < 0.84f) {
                    float tu = (tloc - 0.48f) / 0.36f;
                    tap_dip = sinf(tu * 3.1415926f);
                    hd.tap_pulse = fmaxf(0.0f, 1.0f - tu * 1.15f);
                    hd.hand_sx = 1.0f + tap_dip * 0.22f;
                    hd.hand_sy = 1.0f - tap_dip * 0.22f;
                } else if (mu < 1.0f) {
                    float hs = sinf(mu * 3.1415926f) * 0.14f;
                    hd.hand_sx = 1.0f - hs * 0.6f;
                    hd.hand_sy = 1.0f + hs;
                }
                card_fx = 233.0f + ut * 156.0f;
                card_fy = 352.0f + (1.0f - ut * ut) * 28.0f;
                hd.hand_x = 233.0f + cu * 156.0f;
                hd.hand_y = 352.0f + (1.0f - cu * cu) * 28.0f + 4.0f - hop - tap_dip * 6.0f;
                hd.hand_alpha = 1.0f;
                if (tloc >= 0.56f && tloc < 1.88f) {
                    want_key = holo_sec_a; want_card = holo_sec_a;
                    hd.hand_y += 8.0f * fminf(1.0f, (tloc - 0.56f) / 0.30f);
                    hd.hand_alpha = 0.85f;
                }
                tgt_eye_dx = (want_card >= 0) ? (ut * 6.0f) : (cu * 15.0f);
                tgt_eye_dy = (want_card >= 0) ? 12.0f : 9.0f;
                tgt_eye_lift = -48.0f;
            } else if (el < 4.95f) {
                // 阶段 3：A 卡收回 → 跳跃滑到光砖 B → 轻点 → B 页面弹性展开到面前
                hd.open_amt = 1.0f;
                float tloc = el - 2.90f;
                float uf = TILE_U[holo_sec_a], ut = TILE_U[holo_sec_b];
                float mu = tloc / 0.48f; if (mu > 1.0f) mu = 1.0f;
                float cu = uf + (ut - uf) * ease_in_out_cubic(mu);
                float hop = sinf(mu * 3.1415926f) * 20.0f;
                float tap_dip = 0.0f;
                if (tloc >= 0.48f && tloc < 0.84f) {
                    float tu = (tloc - 0.48f) / 0.36f;
                    tap_dip = sinf(tu * 3.1415926f);
                    hd.tap_pulse = fmaxf(0.0f, 1.0f - tu * 1.15f);
                    hd.hand_sx = 1.0f + tap_dip * 0.22f;
                    hd.hand_sy = 1.0f - tap_dip * 0.22f;
                } else if (mu < 1.0f) {
                    float hs = sinf(mu * 3.1415926f) * 0.14f;
                    hd.hand_sx = 1.0f - hs * 0.6f;
                    hd.hand_sy = 1.0f + hs;
                }
                card_fx = 233.0f + ut * 156.0f;
                card_fy = 352.0f + (1.0f - ut * ut) * 28.0f;
                hd.hand_x = 233.0f + cu * 156.0f;
                hd.hand_y = 352.0f + (1.0f - cu * cu) * 28.0f + 4.0f - hop - tap_dip * 6.0f;
                hd.hand_alpha = 1.0f;
                if (tloc >= 0.56f && tloc < 1.82f) {
                    want_key = holo_sec_b; want_card = holo_sec_b;
                    hd.hand_y += 8.0f * fminf(1.0f, (tloc - 0.56f) / 0.30f);
                    hd.hand_alpha = 0.85f;
                }
                tgt_eye_dx = (want_card >= 0) ? (ut * 6.0f) : (cu * 15.0f);
                tgt_eye_dy = (want_card >= 0) ? 12.0f : 9.0f;
                tgt_eye_lift = -48.0f;
            } else {
                // 阶段 4：圆手先摆到右侧起手，再从右往左挥过 34% 后顺势扫关全息台
                float u = (el - 4.95f) / 0.90f; if (u > 1.0f) u = 1.0f;
                float hu;
                if (u < 0.26f) {
                    float wu = ease_in_out_cubic(u / 0.26f);
                    hu = TILE_U[holo_sec_b] + (1.02f - TILE_U[holo_sec_b]) * wu;
                    hd.open_amt = 1.0f;
                    hd.hand_alpha = 1.0f;
                } else {
                    float su = (u - 0.26f) / 0.74f;
                    hu = 1.02f - ease_in_out_cubic(su) * 2.12f;
                    float cu = (su - 0.34f) / 0.60f;
                    if (cu < 0.0f) cu = 0.0f; else if (cu > 1.0f) cu = 1.0f;
                    hd.open_amt = 1.0f - ease_in_out_cubic(cu);
                    hd.hand_sx = 1.16f; hd.hand_sy = 0.86f;
                    hd.hand_alpha = (su > 0.80f) ? (1.0f - su) / 0.20f : 1.0f;
                    for (int i = 0; i < 9; i++) {
                        float tu = hu + (8 - i) * 0.085f;
                        if (tu <= 1.06f) {
                            hd.trail_x[hd.trail_n] = 233.0f + tu * 156.0f;
                            hd.trail_y[hd.trail_n] = 352.0f + (1.0f - tu * tu) * 28.0f - 2.0f;
                            hd.trail_n++;
                        }
                    }
                }
                hd.hand_x = 233.0f + hu * 156.0f;
                hd.hand_y = 352.0f + (1.0f - hu * hu) * 28.0f - 2.0f;
                tgt_eye_dx = hu * 12.0f * fmaxf(0.2f, hd.open_amt);
                tgt_eye_dy = 6.0f * hd.open_amt;
                tgt_eye_lift = -46.0f * hd.open_amt;
            }
        }

        // 平滑补间：光砖亮度、展开卡弹性缩放、眼神抬起与注视
        for (int i = 0; i < 4; i++) {
            holo_tglow[i] += ((i == want_key ? 1.0f : 0.0f) - holo_tglow[i]) * 0.24f;
            hd.tile_glow[i] = holo_tglow[i];
        }
        if (want_card >= 0) {
            if (holo_card_key != want_card) {
                holo_card_key = want_card;
                holo_card_fx = card_fx;
                holo_card_fy = card_fy;
            }
            holo_card_open += (1.04f - holo_card_open) * 0.24f;
            if (holo_card_open > 1.0f) holo_card_open += (1.0f - holo_card_open) * 0.30f;
        } else {
            holo_card_open += (0.0f - holo_card_open) * 0.28f;
            if (holo_card_open < 0.02f) { holo_card_open = 0.0f; holo_card_key = -1; }
        }
        hd.card_key = holo_card_key;
        hd.card_open = holo_card_open;
        hd.card_from_x = holo_card_fx;
        hd.card_from_y = holo_card_fy;

        if (petting) {
            // 摸头：气泡带冒脉动爱心（越满足越多颗），松手后强制重画文字气泡
            display_hearts(pet > 0.95f ? 3 : (pet > 0.55f ? 2 : 1), (float)t * 0.18f);
            shown_bub[0] = 1; shown_bub[1] = 0;
        } else if (!holo_active) {
            // 想显示的气泡：解锁提示 / 连不上 / 事件 / 网络层动态气泡（全息台期间由展开卡负责显示）
            if (touch_hint_active && (int32_t)(xTaskGetTickCount() - touch_hint_until) >= 0) {
                touch_hint_active = false;
                shown_bub[0] = 1; shown_bub[1] = 0;       // 提示到期后强制恢复网络气泡
            }
            const char *want = touch_hint_active ? TOUCH_HINT_TEXT
                             : offline ? "连不上…"
                             : evt     ? g_evt_bub
                             : g_cyn_mode ? CYN_BUBS[cyn_bub_idx]
                                          : g_dyn_bub;
            if (strncmp(want, shown_bub, sizeof shown_bub) != 0) {   // 台词变了 → 刷气泡
                strncpy(shown_bub, want, sizeof shown_bub - 1);
                shown_bub[sizeof shown_bub - 1] = 0;
                display_bubble(want);
                ESP_LOGI(TAG, "mood=%s net=%d", m->name, (int)g_net);
            }
        }

        // 顶部状态条：摸头时亮电量；解锁窗口内显示细倒计时条；其余清空
        int top_state = -1;
        float unlock_frac = 0.0f;
        if (petting) {
            top_state = 1000 + g_batt * 4 + (g_charging ? 1 : 0);
        } else if (touch_window_open) {
            int32_t rem = (int32_t)(touch_unlock_until - now);
            int32_t tot = (int32_t)pdMS_TO_TICKS(TOUCH_UNLOCK_MS);
            if (rem > 0 && tot > 0) {
                unlock_frac = (float)rem / (float)tot;
                if (unlock_frac > 1.0f) unlock_frac = 1.0f;
                int step = (int)lroundf(unlock_frac * 24.0f);
                if (step < 1) step = 1;
                top_state = step;
            }
        }
        if (top_state != shown_bstate) {
            shown_bstate = top_state;
            if (petting) { power_read(); display_battery(g_batt, g_charging); }
            else if (top_state > 0) { display_unlock_bar(unlock_frac); }
            else { display_unlock_bar(0.0f); }
        }

        // 眨眼（仅启用 blink 的表情）
        float openK = 1.0f;
        if (m->blink) {
            if (blink == 0.0f) { if (--next_blink <= 0) blink = 0.001f; }
            if (blink > 0.0f) {
                blink += 0.30f;
                if (blink >= 2.0f) { blink = 0.0f; next_blink = 45 + (int)(frand() * 120); }
            }
            float ba = (blink > 0.0f) ? sinf(fminf(blink, 1.0f) * (float)M_PI) : 0.0f;
            openK = 1.0f - ba;
        } else { blink = 0.0f; }

        // 呼吸
        float by = sinf((float)t * 0.10f * m->breathe) * 4.0f;

        // 瞟眼
        if (--next_gaze <= 0) {
            gaze_target = (frand() * 2.0f - 1.0f) * 11.0f; gaze_hold = 22;
            next_gaze = 70 + (int)(frand() * 110);
        }
        if (gaze_hold > 0 && --gaze_hold == 0) gaze_target = 0.0f;
        gx += (gaze_target - gx) * 0.18f;

        // IMU：复用本拍单次采样（360° 指南针重力自平衡 + 拿起唤醒 + 摇一摇）
        if (imu_valid && imu_fresh) {
            float ax = imu_ax, ay = imu_ay, az = imu_az;
            // 启动首次竖持自动标定 ax 正立符号，确保正立时为 0°
            if (!roll_cal && fabsf(ax) > 0.55f) {
                roll_ax_sign = (ax >= 0.0f) ? 1.0f : -1.0f;
                roll_cal = true;
            }
            // 屏面重力分量：平放桌面 (inplane < 0.35g) 锁角防乱转，竖起/倾斜时 360° 跟踪
            float inplane = sqrtf(ax * ax + ay * ay);
            if (roll_cal && inplane >= 0.40f) {
                float raw = atan2f(ay, ax * roll_ax_sign); // 右倾为正，逆时针回正
                // 小角度死区（<5° 贴 0° 方便走 2ms 极速正立通道）
                roll_target = (fabsf(raw) < 0.09f) ? 0.0f : raw;
            }
            // 轻微左右倾时保留少量眼神微偏
            float target = ay * 16.0f;
            if (target > 10.0f) target = 10.0f; else if (target < -10.0f) target = -10.0f;
            tilt += (target - tilt) * 0.15f;

            float mot = fabsf(sqrtf(ax * ax + ay * ay + az * az) - 1.0f);   // 偏离 1g = 运动量
            bool moving = mot > 0.06f;
            if (moving) mood_note_motion();               // 有动静 → 不打盹/解除久闲
            TickType_t now = xTaskGetTickCount();
            bool shook = false;
            if (mot < SHAKE_RELEASE_G_THR) shake_peak_latched = false;
            if (mot > SHAKE_STRONG_G_THR && !shake_peak_latched &&
                (int32_t)(now - shake_cd) > 0) {                           // 两次强峰才算摇一摇
                shake_peak_latched = true;
                if ((int32_t)(now - shake_window_until) >= 0) {
                    shake_first_t = now;
                    shake_window_until = now + pdMS_TO_TICKS(SHAKE_WINDOW_MS);
                } else if ((int32_t)(now - shake_first_t) >= (int32_t)pdMS_TO_TICKS(SHAKE_MIN_GAP_MS)) {
                    shook = true;
                    shake_window_until = 0;
                }
            }
            if (shook) {                                                   // 摇一摇 → 哇！
                g_evt_mood = M_SURPRISED; strcpy(g_evt_bub, "哇！");
                g_evt_until = now + pdMS_TO_TICKS(2000);
                shake_cd = now + pdMS_TO_TICKS(2500);
            } else if (moving && !moving_prev && g_mood == M_SLEEPY &&
                       (int32_t)(now - shake_cd) > 0) {                    // 打盹时拿起 → 醒
                g_evt_mood = M_SURPRISED; strcpy(g_evt_bub, "唔…？");
                g_evt_until = now + pdMS_TO_TICKS(1500);
                shake_cd = now + pdMS_TO_TICKS(1800);
            }
            moving_prev = moving;
        }
        float tg = (fabsf(tilt) < 2.0f) ? 0.0f : tilt;   // 死区，去静止噪声

        // ── NOMI 风待机微动作调度（清醒空闲时每 12~22s 随机触发一个小动作）──
        if (nomi_act != ACT_NONE && (petting || holo_active || offline || evt || m == &MOODS[M_SLEEPY])) {
            nomi_act = ACT_NONE;
        }
        if (nomi_act == ACT_NONE && !petting && !holo_active && !offline && !evt &&
            m != &MOODS[M_SLEEPY] && (int32_t)(now - nomi_next) >= 0) {
            nomi_act = 1 + (int)(esp_random() % 5);
            nomi_dir = (esp_random() & 1) ? 1 : -1;
            nomi_t0_us = esp_timer_get_time();
        }

        face_pose_t pose = { .roll = 0.0f, .wink_side = 0, .eye_dy_asym = 0.0f,
                             .eye_scale_asym = 0.0f, .scale_y = 1.0f };
        float act_roll_add = 0.0f, act_gx_add = 0.0f, act_by_add = 0.0f;
        if (nomi_act != ACT_NONE) {
            float el = (float)(esp_timer_get_time() - nomi_t0_us) / 1000000.0f;
            bool done = false;
            switch (nomi_act) {
                case ACT_WINK: // 俏皮 Wink (0.75s)
                    if (el >= 0.75f) { done = true; }
                    else {
                        pose.wink_side = nomi_dir;
                        act_by_add = -sinf((el / 0.75f) * 3.1415926f) * 4.5f;
                    }
                    break;
                case ACT_CURIOUS: // 好奇歪头 + 大小眼 (1.45s)
                    if (el >= 1.45f) { done = true; }
                    else {
                        float u = el < 0.25f ? (el / 0.25f) : (el > 1.15f ? (1.45f - el) / 0.30f : 1.0f);
                        float e = u * u * (3.0f - 2.0f * u);
                        act_roll_add = (float)nomi_dir * 0.19f * e; // ~11° 歪头
                        pose.eye_dy_asym = (float)nomi_dir * 6.5f * e;
                        pose.eye_scale_asym = (float)nomi_dir * 0.10f * e;
                    }
                    break;
                case ACT_DBL_BLINK: // 灵动双连眨 (0.52s)
                    if (el >= 0.52f) { done = true; }
                    else if (m->blink) {
                        float phase = (el < 0.26f) ? (el / 0.26f) : ((el - 0.26f) / 0.26f);
                        openK = 1.0f - sinf(phase * 3.1415926f) * 0.94f;
                    }
                    break;
                case ACT_PEEK: // 东张西望 (1.70s)：左瞄 → 右瞄 → 回中
                    if (el >= 1.70f) { done = true; }
                    else if (el < 0.85f) {
                        float u = el / 0.85f;
                        act_gx_add = -(float)nomi_dir * sinf(u * 3.1415926f) * 16.0f;
                    } else {
                        float u = (el - 0.85f) / 0.85f;
                        act_gx_add = (float)nomi_dir * sinf(u * 3.1415926f) * 16.0f;
                    }
                    break;
                case ACT_BOUNCE: // 开心小弹跳 (0.84s)：Q 弹两下
                    if (el >= 0.84f) { done = true; }
                    else {
                        float p = (el < 0.42f) ? (el / 0.42f) : ((el - 0.42f) / 0.42f);
                        float s = sinf(p * 3.1415926f);
                        act_by_add = -s * 12.0f;
                        pose.scale_y = 1.0f + s * 0.12f - (1.0f - s) * 0.05f;
                    }
                    break;
                default: done = true; break;
            }
            if (done) {
                nomi_act = ACT_NONE;
                nomi_next = now + pdMS_TO_TICKS(12000 + (int)(frand() * 10000));
            }
        }

        // ── Cyn (Absolute Solver) 模式更新：金色求解器旋转 + 机械歪脖 + 故障/X 闪现 ──
        int64_t now_us = esp_timer_get_time();
        float dt_s = (float)(now_us - cyn_last_us) / 1000000.0f;
        if (dt_s < 0.0f || dt_s > 0.2f) dt_s = 0.02f;
        cyn_last_us = now_us;
        if (g_cyn_mode && !petting && !holo_active) {
            cyn_angle += dt_s * 0.90f;
            if (cyn_angle > 6.2831853f) cyn_angle -= 6.2831853f;
            if ((int32_t)(now - cyn_next_tilt) >= 0) {
                static const float CTILTS[6] = { -0.34f, -0.22f, 0.24f, 0.36f, -0.28f, 0.18f };
                cyn_tilt_tgt = CTILTS[esp_random() % 6];
                cyn_next_tilt = now + pdMS_TO_TICKS(2000 + (int)(frand() * 2400));
            }
            cyn_tilt += (cyn_tilt_tgt - cyn_tilt) * 0.20f;
            if ((int32_t)(now - cyn_next_glitch) >= 0) {
                cyn_glitch_until = now + pdMS_TO_TICKS(220 + (int)(frand() * 200));
                if ((esp_random() % 100) < 42) cyn_x_until = now + pdMS_TO_TICKS(320);
                cyn_next_glitch = now + pdMS_TO_TICKS(4500 + (int)(frand() * 4500));
            }
            if ((int32_t)(now - cyn_next_bub) >= 0) {
                cyn_bub_idx = (cyn_bub_idx + 1) % (int)(sizeof(CYN_BUBS) / sizeof(CYN_BUBS[0]));
                cyn_next_bub = now + pdMS_TO_TICKS(3800 + (int)(frand() * 2200));
            }
            pose.cyn_mode    = true;
            pose.cyn_angle   = cyn_angle;
            pose.cyn_glitch  = ((int32_t)(now - cyn_glitch_until) < 0);
            pose.cyn_x_flash = ((int32_t)(now - cyn_x_until) < 0);
            act_roll_add    += cyn_tilt;
        } else {
            cyn_tilt += (0.0f - cyn_tilt) * 0.20f;
            pose.cyn_mode = g_cyn_mode;
            pose.cyn_angle = cyn_angle;
        }

        // 最短路径平滑插值 360° 指南针旋转角（全息台期间也保持重力自平衡！）
        float want_roll = roll_target + act_roll_add;
        float rdiff = want_roll - face_roll;
        while (rdiff >  3.1415926f) rdiff -= 6.2831853f;
        while (rdiff < -3.1415926f) rdiff += 6.2831853f;
        face_roll += rdiff * 0.22f;
        if (fabsf(rdiff) < 0.012f && fabsf(want_roll) < 0.012f) face_roll = 0.0f;
        while (face_roll >  3.1415926f) face_roll -= 6.2831853f;
        while (face_roll < -3.1415926f) face_roll += 6.2831853f;
        pose.roll = face_roll;

        // 朝向：被摸时朝手指蹭；全息台期间眼睛平滑抬起注视圆手与展开卡；否则正常瞟眼 + 微动作 + 极慢防烧屏漂移
        float drift_x = sinf((float)now * 0.000031f) * 4.5f;
        float drift_y = cosf((float)now * 0.000023f) * 3.5f;
        if (!holo_active) {
            tgt_eye_dx = gx + tg + drift_x + act_gx_add;
            tgt_eye_dy = drift_y + act_by_add;
            tgt_eye_lift = 0.0f;
        }
        holo_eye_dx   += (tgt_eye_dx   - holo_eye_dx)   * 0.18f;
        holo_eye_dy   += (tgt_eye_dy   - holo_eye_dy)   * 0.18f;
        holo_eye_lift += (tgt_eye_lift - holo_eye_lift) * 0.16f;

        float gx_eff;
        if (petting) {
            float lean = (g_tx - LCD_W / 2) * 0.16f;
            if (lean > 16.0f) lean = 16.0f; else if (lean < -16.0f) lean = -16.0f;
            gx_eff = lean;
        } else {
            gx_eff = holo_eye_dx;
            by += holo_eye_lift + holo_eye_dy;
            if (m->shake) gx_eff += sinf((float)t * 0.9f) * 3.0f;
        }

        // 亮度：sleepy 且非摸头 → 暗；否则常态
        int wantb = (!petting && m == &MOODS[M_SLEEPY]) ? BRIGHT_SLEEPY : g_user_bright;
        if (wantb != cur_bright) { display_brightness(wantb); cur_bright = wantb; }

        // 表情参数 + 腮红平滑补间（hw / hh / glow / 光晕色 / blush lerp），收敛后贴合目标值以便省电休眠
        float tgt_gr = g_cyn_mode ? 1.00f : m->glow_r;
        float tgt_gg = g_cyn_mode ? 0.80f : m->glow_g;
        float tgt_gb = g_cyn_mode ? 0.16f : m->glow_b;
        float want_blush = m->blush ? (petting ? 1.45f : 1.0f) : 0.0f;
        bool morphing = false;
        if (!anim_seeded) {
            anim_hw = m->hw; anim_hh = m->hh; anim_glow = m->glow;
            anim_gr = tgt_gr; anim_gg = tgt_gg; anim_gb = tgt_gb;
            anim_blush = want_blush;
            anim_seeded = true;
        } else {
            const float k = 0.28f;
            anim_hw    += (m->hw     - anim_hw)    * k;
            anim_hh    += (m->hh     - anim_hh)    * k;
            anim_glow  += (m->glow   - anim_glow)  * k;
            anim_gr    += (tgt_gr    - anim_gr)    * k;
            anim_gg    += (tgt_gg    - anim_gg)    * k;
            anim_gb    += (tgt_gb    - anim_gb)    * k;
            anim_blush += (want_blush - anim_blush) * 0.14f;
            if (fabsf(m->hw - anim_hw) < 0.35f && fabsf(m->hh - anim_hh) < 0.35f &&
                fabsf(m->glow - anim_glow) < 0.35f &&
                fabsf(tgt_gr - anim_gr) < 0.015f &&
                fabsf(tgt_gg - anim_gg) < 0.015f &&
                fabsf(tgt_gb - anim_gb) < 0.015f &&
                fabsf(want_blush - anim_blush) < 0.02f &&
                fabsf(holo_eye_lift) < 0.4f) {
                anim_hw = m->hw; anim_hh = m->hh; anim_glow = m->glow;
                anim_gr = tgt_gr; anim_gg = tgt_gg; anim_gb = tgt_gb;
                anim_blush = want_blush;
                holo_eye_lift = 0.0f;
            } else {
                morphing = true;
            }
        }
        display_set_blush(anim_blush);

        // 省电·按需渲染：画面实际没变就不重画；全息台 / 旋转 / 微动作 / Cyn 旋转期间连续推屏
        int by_q = (int)lroundf(by), gx_q = (int)lroundf(gx_eff), ok_q = (int)lroundf(openK * 20);
        int sw_q = m->sweat ? (int)((t * 2) % 92) : -1;
        int tr_q = m->tear  ? (int)((t * 2) % 56) : -1;
        int roll_q = (int)lroundf(pose.roll * 50.0f);
        bool need = holo_active || holo_flush_clean || g_cyn_mode || (nomi_act != ACT_NONE) ||
                    (roll_q != last_roll_q) || morphing || (m != last_m) ||
                    (by_q != last_by) || (gx_q != last_gx) ||
                    (ok_q != last_ok) || (sw_q != last_sw) || (tr_q != last_tr);
        if (need) {
            mood_t render_m = *m;
            render_m.hw = anim_hw; render_m.hh = anim_hh; render_m.glow = anim_glow;
            render_m.glow_r = anim_gr; render_m.glow_g = anim_gg; render_m.glow_b = anim_gb;
            if (holo_active || holo_flush_clean) {
                hd.roll = face_roll;
                display_face_buf(&render_m, t, by, gx_eff, openK);
                display_holo_deck(&hd);
            } else {
                display_face_pose(&render_m, t, by, gx_eff, openK, &pose);
            }
            last_m = m; last_by = by_q; last_gx = gx_q; last_ok = ok_q;
            last_sw = sw_q; last_tr = tr_q; last_roll_q = roll_q;
        }
        t++;
        bool fast_anim = holo_active || g_cyn_mode || (nomi_act != ACT_NONE) || (fabsf(rdiff) > 0.03f);
        vTaskDelay(fast_anim ? 1 : pdMS_TO_TICKS(need ? 12 : 70));   // 动画/旋转全速跑；常态按需省电
    }
}

void app_main(void)
{
    // 把显示渲染主循环独立钉在 Core 1，避免被 Core 0 的 WiFi/LWIP/esp_timer 抢占抖动
    xTaskCreatePinnedToCore(render_task, "render", 16384, NULL, 4, NULL, 1);
}
