// 显示层：CO5300 面板 + 分块推屏 + SDF 画眼 + 字库 + 气泡/电量/媒体
// 拥有面板句柄、PSRAM 缓冲、几何常量；对外只暴露高层"画什么"的接口。
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "mood.h"               // mood_t

#define LCD_W 466
#define LCD_H 466               // 屏幕尺寸（屏中心 x = LCD_W/2）

bool display_init(void);        // 面板 + 分配缓冲 + 清屏；缓冲失败返回 false
void display_clear(void);
void display_face(const mood_t *m, int t, float by, float gx, float openK);

// NOMI 微动作 + 360° 指南针重力自平衡 + Cyn (Absolute Solver) 姿态参数
typedef struct {
    float roll;           // 画面逆时针旋转角 (rad)，0=正立
    int   wink_side;      // 0=无, -1=左眼wink(∩), 1=右眼wink(∩)
    float eye_dy_asym;    // 好奇歪头：左眼 +dy / 右眼 -dy
    float eye_scale_asym; // 大小眼：左*(1+s) / 右*(1-s)
    float scale_y;        // 弹性小弹跳纵向缩放 (1.0=正常)
    bool  cyn_mode;       // Cyn (Absolute Solver) 模式：右眼旋转金色求解器
    float cyn_angle;      // 求解器符号旋转角 (rad)
    bool  cyn_glitch;     // 水平故障抖动条纹
    bool  cyn_x_flash;    // Murder Drone 大号金色 X 杀戮眼闪现
} face_pose_t;
void display_face_pose(const mood_t *m, int t, float by, float gx, float openK, const face_pose_t *pose);
void display_bubble(const char *s);              // 空串=清气泡带
void display_battery(int pct, bool charging);    // pct<0=清除
void display_unlock_bar(float frac);             // 顶部解锁进度条（frac<=0 清除，0<frac<=1 进度）
void display_stats(void);                        // legacy 手搓数值页；当前 page1 已由 LVGL 仪表盘接管
bool display_image(const uint8_t *raw, size_t len); // 媒体页：直接 blit 466×466 RGB565 原始数据
void display_blit(const uint8_t *px, int x, int y, int w, int h);  // 把 w×h RGB565 块推到 (x,y)（媒体帧）
void display_blit_fit(const uint8_t *px, int w, int h);            // 最近邻放大铺满屏（媒体帧：小源大显示）
void display_message(const char *s);             // 屏中央一行白字（载入/出错提示）
void display_settings(int bright, const char *ssid, const char *ip, int rssi, int btn_hot);  // 设置页
int  display_settings_hit(int sx, int sy, int *bright);  // 设置页命中:0空白/1滑块/2按钮
void display_touchdot(int sx, int sy);                   // 【调试】触摸校准十字
void display_hearts(int n, float phase);          // 摸头时气泡带冒 n 颗脉动爱心
void display_brightness(int pct);                // 面板亮度 0–100（省电）
void display_set_blush(float amt);               // 腮红补间系数（<0 使用 mood.blush，>=0 按系数平滑淡入淡出）
void display_face_buf(const mood_t *m, int t, float by, float gx, float openK); // 仅渲进 g_face 缓冲不推屏
void display_boot_frame(float el);               // 科幻 AMOLED 开机动画（el = 0..2.1s）

// 正面 2.5D 弧形全息台 + 哆啦A梦圆手 + 弹性展开页面卡渲染参数
typedef struct {
    float open_amt;
    float tile_glow[4];
    int   card_key;
    float card_open;
    float card_from_x, card_from_y;
    float hand_x, hand_y;
    float hand_sx, hand_sy;
    float hand_alpha;
    float tap_pulse;
    float trail_x[10], trail_y[10];
    int   trail_n;
    int   t;
    float roll;           // 360° 指南针旋转角 (rad)，0=正立
} holo_deck_t;
void display_holo_deck(const holo_deck_t *h);    // 高帧率合成脸+全息台+展开卡+圆手整屏推
