#include "display.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_lcd_co5300.h"
#include "esp_lcd_panel_io.h"
#include "esp_lcd_panel_ops.h"
#include "esp_lcd_panel_vendor.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "font_cjk.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mood.h"    // g_stat
#include "power.h"   // g_batt
#include "version.h" // FW_VERSION
#include <math.h>
#include <stdio.h>
#include <string.h>

static const char *TAG = "display";

// ── 板级引脚（官方 BSP）──
#define LCD_HOST SPI2_HOST
#define PIN_LCD_CS 12
#define PIN_LCD_PCLK 38
#define PIN_LCD_D0 4
#define PIN_LCD_D1 5
#define PIN_LCD_D2 6
#define PIN_LCD_D3 7
#define PIN_LCD_RST 39
#define LCD_X_GAP 0x06
#define LCD_Y_GAP 0x00

// ── 脸几何 ──
#define CXC (LCD_W / 2) // 233
#define EYEY 227
#define GAP 92 // 两眼中心 = CXC ± GAP

// ── 脸矩形（覆盖最大眼形 + 动态范围；只重画/推这块）──
#define RX0 45
#define RY0 120
#define RW 378
#define RH 224
#define FACE_CHUNK                                                             \
  24 // 双缓冲乒乓分块高度（2×24行 = 原 48 行同体积内部 DMA RAM，DMA 与 memcpy
     // 重叠）

// 底部气泡带
#define BUB_Y0 350
#define BUB_H 62

// 顶部状态区（电量 / 解锁进度条）
#define TOPW 120
#define TOPH 26
#define TOPX ((LCD_W - TOPW) / 2)
#define TOPY 22

static esp_lcd_panel_handle_t s_panel;
static SemaphoreHandle_t s_blit_done;
static int64_t g_render_us, g_blit_us;
static uint16_t *g_face; // 脸区域渲染目标（PSRAM, RW×RH）
static uint16_t *g_bub;  // 气泡带渲染目标（PSRAM, LCD_W×BUB_H）
static uint16_t *g_top;  // 顶部电量指示（PSRAM, TOPW×TOPH）
static uint16_t *g_holo; // 开机动画 / 全息台整屏合成画布（PSRAM, LCD_W×LCD_H）
static uint16_t
    *g_chunk[2]; // 乒乓双内部 DMA 缓冲（各 LCD_W×FACE_CHUNK），零额外内部 RAM
static float s_blush_amt =
    -1.0f; // <0 沿用 mood.blush；>=0 按平滑补间系数淡入淡出
static bool s_was_rotated =
    false; // 上一帧是否用了 360×360 旋转框（回正立时自动清外缘）

static bool IRAM_ATTR on_color_done(esp_lcd_panel_io_handle_t io,
                                    esp_lcd_panel_io_event_data_t *e,
                                    void *ctx) {
  BaseType_t hp = pdFALSE;
  xSemaphoreGiveFromISR(s_blit_done, &hp);
  return hp == pdTRUE;
}

static inline uint16_t sw16(uint16_t v) {
  return (uint16_t)((v << 8) | (v >> 8));
}

// 圆角盒 SDF（填充眼：round/wide/strain）
static inline float rbox_dist(float px, float py, float ex, float ey, float hw,
                              float hh, float cr) {
  float qx = fabsf(px - ex) - (hw - cr);
  float qy = fabsf(py - ey) - (hh - cr);
  float mx = qx > 0 ? qx : 0, my = qy > 0 ? qy : 0;
  float outside =
      (mx > 0.0f && my > 0.0f) ? sqrtf(mx * mx + my * my) : (mx + my);
  float inside = (qx > qy ? qx : qy);
  if (inside > 0)
    inside = 0;
  return outside + inside - cr;
}

// 点到线段距离（squeeze 折线用）
static inline float seg_dist(float px, float py, float ax, float ay, float bx,
                             float by) {
  float vx = bx - ax, vy = by - ay, wx = px - ax, wy = py - ay;
  float c2 = vx * vx + vy * vy;
  float t = c2 > 0 ? (vx * wx + vy * wy) / c2 : 0;
  if (t < 0)
    t = 0;
  else if (t > 1)
    t = 1;
  float dx = px - (ax + t * vx), dy = py - (ay + t * vy);
  return sqrtf(dx * dx + dy * dy);
}

// 统一眼形 SDF：d<=0 为“眼内/笔画上”，d∈(0,glow) 为光晕
static float eye_sdf(eye_shape_t shape, float px, float py, float ex, float ey,
                     float hw, float hh) {
  switch (shape) {
  default:
  case EYE_ROUND:
  case EYE_WIDE:
  case EYE_STRAIN:
    return rbox_dist(px, py, ex, ey, hw, hh, fminf(hw, hh));
  case EYE_HAPPY: { // ∩ 上拱描边（一步牛顿投影 + 端点渐细）
    const float a = hh * 0.7f;
    float t = (px - ex) / hw;
    if (t < -1.0f)
      t = -1.0f;
    else if (t > 1.0f)
      t = 1.0f;
    float cxp = ex + hw * t;
    float yc = ey - a * (1.0f - t * t);
    float ty = 2.0f * a * t;
    float dt = ((px - cxp) * hw + (py - yc) * ty) / (hw * hw + ty * ty);
    t += dt;
    if (t < -1.0f)
      t = -1.0f;
    else if (t > 1.0f)
      t = 1.0f;
    cxp = ex + hw * t;
    yc = ey - a * (1.0f - t * t);
    float dx = px - cxp, dy = py - yc;
    float th = 7.2f - 2.2f * t * t;
    return sqrtf(dx * dx + dy * dy) - th;
  }
  case EYE_SLEEPY: { // ∪ 下弯描边（闭眼，一步牛顿投影 + 端点渐细）
    const float a = hh * 0.6f;
    float t = (px - ex) / hw;
    if (t < -1.0f)
      t = -1.0f;
    else if (t > 1.0f)
      t = 1.0f;
    float cxp = ex + hw * t;
    float yc = ey + a * (1.0f - t * t);
    float ty = -2.0f * a * t;
    float dt = ((px - cxp) * hw + (py - yc) * ty) / (hw * hw + ty * ty);
    t += dt;
    if (t < -1.0f)
      t = -1.0f;
    else if (t > 1.0f)
      t = 1.0f;
    cxp = ex + hw * t;
    yc = ey + a * (1.0f - t * t);
    float dx = px - cxp, dy = py - yc;
    float th = 7.0f - 2.0f * t * t;
    return sqrtf(dx * dx + dy * dy) - th;
  }
  case EYE_SQUEEZE: { // >< 两个折线
    const float th = 6.0f;
    float d1 = seg_dist(px, py, ex - hw, ey - 0.4f * hh, ex - 0.05f * hw, ey);
    float d2 = seg_dist(px, py, ex - 0.05f * hw, ey, ex - hw, ey + 0.4f * hh);
    float d3 = seg_dist(px, py, ex + hw, ey - 0.4f * hh, ex + 0.05f * hw, ey);
    float d4 = seg_dist(px, py, ex + 0.05f * hw, ey, ex + hw, ey + 0.4f * hh);
    float m = fminf(fminf(d1, d2), fminf(d3, d4));
    return m - th;
  }
  }
}

// 水滴：圆身 + 上尖
static inline bool in_drop(float px, float py, float cx, float cy, float r) {
  const float dx = px - cx, dy = py - cy;
  if (dx * dx + dy * dy <= r * r)
    return true;
  if (dy < 0 && dy > -1.9f * r) {
    const float tt = -dy / (1.9f * r);
    if (fabsf(dx) <= r * 0.75f * (1.0f - tt))
      return true;
  }
  return false;
}

// 在 strip 上盖一颗水滴（小包围盒，裁到脸矩形内，最上层）
static void stamp_drop(uint16_t *strip, float cx, float cy, float r,
                       uint16_t color) {
  int x0 = (int)(cx - r), x1 = (int)(cx + r) + 1;
  int y0 = (int)(cy - 1.9f * r), y1 = (int)(cy + r) + 1;
  if (x0 < RX0)
    x0 = RX0;
  if (x1 > RX0 + RW)
    x1 = RX0 + RW;
  if (y0 < RY0)
    y0 = RY0;
  if (y1 > RY0 + RH)
    y1 = RY0 + RH;
  const uint16_t sc = sw16(color);
  for (int y = y0; y < y1; y++)
    for (int x = x0; x < x1; x++)
      if (in_drop((float)x, (float)y, cx, cy, r))
        strip[(size_t)(y - RY0) * RW + (x - RX0)] = sc;
}

// 推一块到屏：NO_MEM 时重试（WiFi 满负荷会临时抢内部RAM，宁可丢帧不崩）
static void safe_blit(int x0, int y0, int x1, int y1, const uint16_t *buf) {
  for (int k = 0; k < 6; k++) {
    if (esp_lcd_panel_draw_bitmap(s_panel, x0, y0, x1, y1, buf) == ESP_OK) {
      xSemaphoreTake(s_blit_done, portMAX_DELAY);
      return;
    }
    vTaskDelay(pdMS_TO_TICKS(4)); // 等 WiFi 释放点内存再试
  }
  ESP_LOGW(TAG, "blit 跳过(内存紧张)");
}

// 乒乓双缓冲推屏：把 PSRAM 源(宽 w 高 h) 边 memcpy 下一块、边 DMA 推当前块
static void blit_psram(const uint16_t *src, int x0, int y0, int w, int h) {
  int cur = 0;
  bool inflight = false;
  for (int y = 0; y < h; y += FACE_CHUNK) {
    int rows = (y + FACE_CHUNK <= h) ? FACE_CHUNK : (h - y);
    uint16_t *buf = g_chunk[cur];
    memcpy(buf, src + (size_t)y * w, (size_t)rows * w * 2);
    if (inflight) {
      xSemaphoreTake(s_blit_done, portMAX_DELAY);
      inflight = false;
    }
    for (int k = 0; k < 6; k++) {
      if (esp_lcd_panel_draw_bitmap(s_panel, x0, y0 + y, x0 + w, y0 + y + rows,
                                    buf) == ESP_OK) {
        inflight = true;
        break;
      }
      vTaskDelay(pdMS_TO_TICKS(4));
    }
    cur ^= 1;
  }
  if (inflight)
    xSemaphoreTake(s_blit_done, portMAX_DELAY);
}

// 快速近似 sqrtf（ESP32-S3 无硬件 FSQRT，2 次牛顿迭代精度 <1e-5，快 ~6 倍）
static inline float fast_sqrtf(float x) {
  if (x <= 0.0f)
    return 0.0f;
  union {
    float f;
    uint32_t i;
  } u = {x};
  u.i = 0x5f3759dfU - (u.i >> 1);
  float y = u.f;
  y = y * (1.5f - 0.5f * x * y * y);
  y = y * (1.5f - 0.5f * x * y * y);
  return x * y;
}

// 紧凑局部加性腮红（只遍历眼下两块 52×52 小区域，替代全屏 8.4 万像素判断）
static void stamp_blush(uint16_t *strip, float cx, float cy, float R, float k) {
  if (k <= 0.01f)
    return;
  const float R2 = R * R, inv_R = 1.0f / R;
  int x0 = (int)(cx - R), x1 = (int)(cx + R) + 1;
  int y0 = (int)(cy - R), y1 = (int)(cy + R) + 1;
  if (x0 < RX0)
    x0 = RX0;
  if (x1 > RX0 + RW)
    x1 = RX0 + RW;
  if (y0 < RY0)
    y0 = RY0;
  if (y1 > RY0 + RH)
    y1 = RY0 + RH;
  for (int y = y0; y < y1; y++) {
    float dy = (float)y - cy, dy2 = dy * dy;
    uint16_t *row = strip + (size_t)(y - RY0) * RW;
    for (int x = x0; x < x1; x++) {
      float dx = (float)x - cx;
      float rr = dx * dx + dy2;
      if (rr >= R2)
        continue;
      float bi = 1.0f - fast_sqrtf(rr) * inv_R;
      bi = bi * bi * k;
      int bR = (int)(14.0f * bi), bG = (int)(4.0f * bi), bB = (int)(5.0f * bi);
      uint16_t cur = sw16(row[x - RX0]);
      if (cur == 0xFFFF)
        continue; // 纯白眼芯盖住一切
      int cR = ((cur >> 11) & 31) + bR;
      if (cR > 31)
        cR = 31;
      int cG = ((cur >> 5) & 63) + bG;
      if (cG > 63)
        cG = 63;
      int cB = (cur & 31) + bB;
      if (cB > 31)
        cB = 31;
      row[x - RX0] = sw16((uint16_t)((cR << 11) | (cG << 5) | cB));
    }
  }
}

// 画一帧脸（利用双目镜像 + 预计算光晕查找表，提速 6~10×；blit=true 时分块推屏）
static void draw_face_frame(const mood_t *m, int t, float by, float gx,
                            float openK, bool do_blit) {
  uint16_t *strip = g_face;
  const float eyeYc = EYEY + by;
  const float hw = m->hw;
  const float glow = m->glow > 1.0f ? m->glow : 1.0f;
  const float inv_glow = 1.0f / glow;
  const bool filled =
      (m->shape == EYE_ROUND || m->shape == EYE_WIDE || m->shape == EYE_STRAIN);
  float hh = m->hh;
  if (filled) {
    hh *= openK;
    if (hh < 3.0f)
      hh = 3.0f;
  } // 眨眼压扁（仅填充眼）
  const float exL = CXC - GAP + gx, exR = CXC + GAP + gx;
  const int eye_dx = 2 * GAP; // 两眼中心精确整数间距 184px

  // 预计算 64 级光晕 RGB565 查找表（已字节序交换）+ 8
  // 级外缘染边表，循环内零浮点转色
  const float gr = 31.0f * m->glow_r, gg = 63.0f * m->glow_g,
              gb = 31.0f * m->glow_b;
  uint16_t glow_lut[65];
  for (int i = 0; i <= 64; i++) {
    float gi = 1.0f - (float)i * (1.0f / 64.0f);
    gi *= gi;
    int R = (int)(gr * gi);
    if (R > 31)
      R = 31;
    int G = (int)(gg * gi);
    if (G > 63)
      G = 63;
    int B = (int)(gb * gi);
    if (B > 31)
      B = 31;
    glow_lut[i] = sw16((uint16_t)((R << 11) | (G << 5) | B));
  }
  uint16_t rim_lut[9];
  for (int i = 0; i <= 8; i++) {
    float edge = (float)i * (2.0f / 8.0f) * 0.175f;
    float inv = 1.0f - edge;
    int R = (int)(31.0f * inv + gr * edge);
    if (R > 31)
      R = 31;
    int G = (int)(63.0f * inv + gg * edge);
    if (G > 63)
      G = 63;
    int B = (int)(31.0f * inv + gb * edge);
    if (B > 31)
      B = 31;
    rim_lut[i] = sw16((uint16_t)((R << 11) | (G << 5) | B));
  }

  const int64_t tr0 = esp_timer_get_time();
  memset(strip, 0x00, (size_t)RW * RH * 2);

  // 仅计算左眼单侧包围盒，对称镜像写入左右两眼（4×~8× 提速！）
  const int bbx_i = (int)(hw + glow + 2.0f) + 1;
  const int bby_i = (int)(hh + glow + 10.0f) + 1;
  const int cxL = (int)lroundf(exL), cyI = (int)lroundf(eyeYc);

  if (filled) {
    // 填充圆角眼 4 象限完全对称 → 只算 1 个象限镜像 8 份！
    const float cr = fminf(hw, hh);
    const float bx = hw - cr, by_c = hh - cr;
    const float core_lim = (cr > 2.0f) ? (cr - 2.0f) * (cr - 2.0f) : 0.0f;
    const float out_lim = (cr + glow) * (cr + glow);
    for (int dy = 0; dy <= bby_i; dy++) {
      float qy = (float)dy - by_c;
      float my = qy > 0.0f ? qy : 0.0f;
      float my2 = my * my;
      int y_top = cyI - dy - RY0, y_bot = cyI + dy - RY0;
      bool ok_t = ((unsigned)y_top < RH), ok_b = ((unsigned)y_bot < RH);
      if (!ok_t && !ok_b)
        continue;
      uint16_t *rt = ok_t ? (strip + (size_t)y_top * RW) : NULL;
      uint16_t *rb = ok_b ? (strip + (size_t)y_bot * RW) : NULL;

      for (int dx = 0; dx <= bbx_i; dx++) {
        float qx = (float)dx - bx;
        float mx = qx > 0.0f ? qx : 0.0f;
        uint16_t col;
        if (mx > 0.0f && my > 0.0f) {
          float d2 = mx * mx + my2;
          if (d2 >= out_lim)
            break; // 该行剩余更远像素全部在外，直接跳出！
          if (d2 <= core_lim) {
            col = 0xFFFF;
          } else {
            float d = fast_sqrtf(d2) - cr;
            if (d <= -2.0f)
              col = 0xFFFF;
            else if (d <= 0.0f) {
              int idx = (int)((d + 2.0f) * 4.0f);
              col = rim_lut[idx < 0 ? 0 : (idx > 8 ? 8 : idx)];
            } else {
              int idx = (int)(d * inv_glow * 64.0f);
              col = glow_lut[idx > 64 ? 64 : idx];
            }
          }
        } else {
          float d =
              (mx + my) +
              (qx > qy ? (qx < 0.0f ? qx : 0.0f) : (qy < 0.0f ? qy : 0.0f)) -
              cr;
          if (d >= glow)
            continue;
          if (d <= -2.0f)
            col = 0xFFFF;
          else if (d <= 0.0f) {
            int idx = (int)((d + 2.0f) * 4.0f);
            col = rim_lut[idx < 0 ? 0 : (idx > 8 ? 8 : idx)];
          } else {
            int idx = (int)(d * inv_glow * 64.0f);
            col = glow_lut[idx > 64 ? 64 : idx];
          }
        }
        int xl1 = cxL - dx - RX0, xl2 = cxL + dx - RX0;
        int xr1 = xl1 + eye_dx, xr2 = xl2 + eye_dx;
        if (rt) {
          if ((unsigned)xl1 < RW)
            rt[xl1] = col;
          if ((unsigned)xl2 < RW)
            rt[xl2] = col;
          if ((unsigned)xr1 < RW)
            rt[xr1] = col;
          if ((unsigned)xr2 < RW)
            rt[xr2] = col;
        }
        if (rb && dy > 0) {
          if ((unsigned)xl1 < RW)
            rb[xl1] = col;
          if ((unsigned)xl2 < RW)
            rb[xl2] = col;
          if ((unsigned)xr1 < RW)
            rb[xr1] = col;
          if ((unsigned)xr2 < RW)
            rb[xr2] = col;
        }
      }
    }
  } else {
    // 描边眼形（HAPPY / SLEEPY / SQUEEZE）：左右对称 → 只算左眼右半（dx >=
    // 0）镜像 4 份！
    int y0 = cyI - bby_i, y1 = cyI + bby_i;
    if (y0 < RY0)
      y0 = RY0;
    if (y1 >= RY0 + RH)
      y1 = RY0 + RH - 1;
    for (int y = y0; y <= y1; y++) {
      float py = (float)y;
      uint16_t *row = strip + (size_t)(y - RY0) * RW;
      for (int dx = 0; dx <= bbx_i; dx++) {
        float d =
            eye_sdf(m->shape, (float)(cxL + dx), py, (float)cxL, eyeYc, hw, hh);
        if (d >= glow)
          continue;
        uint16_t col;
        if (d <= -2.0f)
          col = 0xFFFF;
        else if (d <= 0.0f) {
          int idx = (int)((d + 2.0f) * 4.0f);
          col = rim_lut[idx < 0 ? 0 : (idx > 8 ? 8 : idx)];
        } else {
          int idx = (int)(d * inv_glow * 64.0f);
          col = glow_lut[idx > 64 ? 64 : idx];
        }
        int xl1 = cxL - dx - RX0, xl2 = cxL + dx - RX0;
        int xr1 = xl1 + eye_dx, xr2 = xl2 + eye_dx;
        if ((unsigned)xl1 < RW)
          row[xl1] = col;
        if ((unsigned)xl2 < RW)
          row[xl2] = col;
        if ((unsigned)xr1 < RW)
          row[xr1] = col;
        if ((unsigned)xr2 < RW)
          row[xr2] = col;
      }
    }
  }

  // 局部加性腮红（仅扫描两块小圆区，平滑淡入淡出）
  const float blush_k =
      (s_blush_amt >= 0.0f) ? s_blush_amt : (m->blush ? 1.0f : 0.0f);
  if (blush_k > 0.01f) {
    const float blush_y = eyeYc + hh + glow * 0.5f + 8.0f;
    const float BLUSH_R =
        26.0f + (blush_k > 1.0f ? (blush_k - 1.0f) * 8.0f : 0.0f);
    stamp_blush(strip, exL - hw * 0.15f, blush_y, BLUSH_R, blush_k);
    stamp_blush(strip, exR + hw * 0.15f, blush_y, BLUSH_R, blush_k);
  }

  // 配件：汗滴 / 蓝泪（盖在最上层，按帧号下落）
  if (m->sweat) {
    float sx = exR + hw + 9.0f;
    float sy = (eyeYc - hh - 4.0f) + (float)((t * 2) % 92);
    stamp_drop(strip, sx, sy, 6.0f,
               (uint16_t)((20 << 11) | (44 << 5) | 31)); // 浅蓝白汗
  }
  if (m->tear) {
    float ty = eyeYc + hh * 0.5f + (float)((t * 2) % 56);
    uint16_t blue = (uint16_t)((9 << 11) | (28 << 5) | 31);
    stamp_drop(strip, exL, ty, 5.5f, blue);
    stamp_drop(strip, exR, ty, 5.5f, blue);
  }

  const int64_t tr1 = esp_timer_get_time();
  if (do_blit)
    blit_psram(strip, RX0, RY0, RW, RH); // 乒乓分块推
  g_render_us = tr1 - tr0;
  g_blit_us = esp_timer_get_time() - tr1;
}

// ── 文字 / 气泡 ──────────────────────────────────────────
static uint32_t utf8_next(const char **pp) {
  const uint8_t *p = (const uint8_t *)*pp;
  uint32_t cp;
  int n;
  if (p[0] < 0x80) {
    cp = p[0];
    n = 1;
  } else if ((p[0] & 0xE0) == 0xC0) {
    cp = p[0] & 0x1F;
    n = 2;
  } else if ((p[0] & 0xF0) == 0xE0) {
    cp = p[0] & 0x0F;
    n = 3;
  } else if ((p[0] & 0xF8) == 0xF0) {
    cp = p[0] & 0x07;
    n = 4;
  } else {
    cp = p[0];
    n = 1;
  }
  for (int i = 1; i < n; i++)
    if ((p[i] & 0xC0) == 0x80)
      cp = (cp << 6) | (p[i] & 0x3F);
  *pp += n;
  return cp;
}

static int glyph_index(uint32_t cp) {
  int lo = 0, hi = FONT_N - 1;
  while (lo <= hi) {
    int mid = (lo + hi) >> 1;
    uint32_t v = FONT_CP[mid];
    if (v == cp)
      return mid;
    if (v < cp)
      lo = mid + 1;
    else
      hi = mid - 1;
  }
  return -1;
}

static int text_width(const char *s) {
  int w = 0;
  const char *p = s;
  while (*p) {
    uint32_t cp = utf8_next(&p);
    int i = glyph_index(cp);
    w += (i >= 0 ? FONT_ADV[i] : FONT_W / 2) + 1;
  }
  return w;
}

// 把字串画进 buf（stride 宽 / h 高，超出裁掉）
static void draw_text(uint16_t *buf, int stride, int h, int x, int y,
                      const char *s, uint16_t color) {
  const uint16_t sc = sw16(color);
  const char *p = s;
  while (*p) {
    uint32_t cp = utf8_next(&p);
    int i = glyph_index(cp);
    int adv = FONT_W / 2;
    if (i >= 0) {
      adv = FONT_ADV[i];
      const uint8_t *g = &FONT_BMP[(size_t)i * FONT_BYTES];
      for (int gy = 0; gy < FONT_H; gy++)
        for (int gx = 0; gx < FONT_W; gx++)
          if (g[gy * FONT_ROWBYTES + (gx >> 3)] & (0x80 >> (gx & 7))) {
            int px = x + gx, py = y + gy;
            if (px >= 0 && px < stride && py >= 0 && py < h)
              buf[(size_t)py * stride + px] = sc;
          }
    }
    x += adv + 1;
  }
}

// 画底部气泡带：深色磨砂胶囊 + 1px 描边 + 上尖三角 +
// 白字；空串=清黑。每次切表情才调一次。
static void draw_bubble(const char *s) {
  uint16_t *buf = g_bub;
  memset(buf, 0x00, (size_t)LCD_W * BUB_H * 2);
  if (s && s[0]) {
    const uint16_t FILL = sw16(0x10C4); // #141822 深色磨砂底
    const uint16_t BORD = sw16(0x4ACE); // #4A5870 1px 淡蓝灰边框
    const int pad = 16;
    const int tw = text_width(s);
    int bh = FONT_H + 14;
    if (bh > BUB_H - 12)
      bh = BUB_H - 12;
    int bw = tw + pad * 2;
    if (bw < bh)
      bw = bh;
    if (bw > LCD_W - 12)
      bw = LCD_W - 12;
    const int bx = (LCD_W - bw) / 2, by = (BUB_H - bh) / 2 + 4;
    const float cx = bx + (bw - 1) * 0.5f, cy = by + (bh - 1) * 0.5f;
    const float hwf = (bw - 1) * 0.5f, hhf = (bh - 1) * 0.5f;

    // 胶囊主体 + 1px 边框
    for (int yy = 0; yy < bh; yy++) {
      int py = by + yy;
      if (py < 0 || py >= BUB_H)
        continue;
      for (int xx = 0; xx < bw; xx++) {
        int px = bx + xx;
        if (px < 0 || px >= LCD_W)
          continue;
        float d = rbox_dist((float)px, (float)py, cx, cy, hwf, hhf, hhf);
        if (d <= -1.0f)
          buf[(size_t)py * LCD_W + px] = FILL;
        else if (d <= 0.25f)
          buf[(size_t)py * LCD_W + px] = BORD;
      }
    }
    // 上尖三角（带 1px 描边，底边与胶囊无缝融合）
    const int th = 7;
    for (int ty = 0; ty <= th; ty++) {
      int py = by - th + ty;
      if (py < 0 || py >= BUB_H)
        continue;
      for (int tx = -ty; tx <= ty; tx++) {
        int px = LCD_W / 2 + tx;
        if (px < 0 || px >= LCD_W)
          continue;
        bool is_edge = (tx == -ty || tx == ty);
        buf[(size_t)py * LCD_W + px] = is_edge ? BORD : FILL;
      }
    }
    draw_text(buf, LCD_W, BUB_H, bx + (bw - tw) / 2, by + (bh - FONT_H) / 2, s,
              0xFFFF);
  }
  blit_psram(buf, 0, BUB_Y0, LCD_W, BUB_H);
}

// RGB565 线性混合（按主机小端 RGB565 混合）
static inline uint16_t blend565(uint16_t bg, uint16_t fg, float a) {
  if (a <= 0.0f)
    return bg;
  if (a >= 1.0f)
    return fg;
  int br = (bg >> 11) & 31, bgc = (bg >> 5) & 63, bb = bg & 31;
  int fr = (fg >> 11) & 31, fgc = (fg >> 5) & 63, fb = fg & 31;
  int r = br + (int)((fr - br) * a + 0.5f);
  int g = bgc + (int)((fgc - bgc) * a + 0.5f);
  int b = bb + (int)((fb - bb) * a + 0.5f);
  return (uint16_t)((r << 11) | (g << 5) | b);
}

// 5×7 迷你数字 + '%' 点阵（用于顶部电量百分比，2× 放大成 10×14）
static void draw_mini_glyph(uint16_t *buf, int stride, int h, int ox, int oy,
                            char ch, uint16_t col_sw) {
  static const uint8_t DIG[11][7] = {
      {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}, // 0
      {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}, // 1
      {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}, // 2
      {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E}, // 3
      {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}, // 4
      {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}, // 5
      {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}, // 6
      {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}, // 7
      {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}, // 8
      {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}, // 9
      {0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13}, // %
  };
  int idx = (ch >= '0' && ch <= '9') ? (ch - '0') : (ch == '%' ? 10 : -1);
  if (idx < 0)
    return;
  for (int gy = 0; gy < 7; gy++) {
    uint8_t row = DIG[idx][gy];
    for (int gx = 0; gx < 5; gx++) {
      if (!(row & (0x10 >> gx)))
        continue;
      for (int sy = 0; sy < 2; sy++)
        for (int sx = 0; sx < 2; sx++) {
          int px = ox + gx * 2 + sx, py = oy + gy * 2 + sy;
          if (px >= 0 && px < stride && py >= 0 && py < h)
            buf[(size_t)py * stride + px] = col_sw;
        }
    }
  }
}

// 顶部电量指示：iOS/Watch 风格抗锯齿圆角电池 + 充电闪电 +
// 百分比数字。pct<0=清除。
static void draw_battery(int pct, bool charging) {
  memset(g_top, 0x00, (size_t)TOPW * TOPH * 2);
  if (pct >= 0) {
    if (pct > 100)
      pct = 100;
    char txt[8];
    int len = snprintf(txt, sizeof txt, "%d%%", pct);

    const int bw = 40, bh = 20, gap = 8;
    const int tw = len * 12 - 2;
    const int total_w = bw + 5 + gap + tw;
    const int bx = (TOPW - total_w) / 2;
    const int by = (TOPH - bh) / 2;

    const uint16_t c_bg = 0x0000;
    const uint16_t c_cavity = 0x10C4;            // #141923 深灰内腔
    const uint16_t c_border = 0x8D17;            // #8FA0B8 柔银边框
    const uint16_t c_fill = charging   ? 0x3DFF  // #38BDF8 天青
                            : pct > 40 ? 0x262B  // #22C55E 翡翠绿
                            : pct > 15 ? 0xF4E1  // #F59E0B 琥珀黄
                                       : 0xEA28; // #EF4444 珊瑚红
    const uint16_t c_text = sw16(0xE77E);        // #E6EDF7 柔白

    // 1) 圆角电池外壳（SDF 抗锯齿）+ 右侧圆角正极帽
    const float cx = bx + (bw - 1) * 0.5f, cy = by + (bh - 1) * 0.5f;
    const float hw = (bw - 1) * 0.5f, hh = (bh - 1) * 0.5f;
    const float cr = 5.0f, bth = 1.6f;

    // 内部填充条参数（左右各留 3px 内边距，按 pct 比例填充）
    const int pad = 3;
    const int max_fw = bw - pad * 2;
    int fw = (max_fw * pct + 50) / 100;
    if (pct > 0 && fw < 4)
      fw = 4;
    const float fcx = bx + pad + (fw - 1) * 0.5f;
    const float fhw = (fw - 1) * 0.5f, fhh = (bh - pad * 2 - 1) * 0.5f;
    const float fcr = fhw < 2.5f ? fhw : 2.5f;

    // 正极帽（宽 3 高 8，距右框 2px）
    const float ncx = bx + bw + 2.5f, ncy = cy;

    for (int py = 0; py < TOPH; py++) {
      for (int px = bx - 1; px <= bx + bw + 6; px++) {
        if (px < 0 || px >= TOPW)
          continue;
        uint16_t col = c_bg;
        float d_out = rbox_dist((float)px, (float)py, cx, cy, hw, hh, cr);
        if (d_out < 1.0f) {
          float a_out = 0.5f - d_out;
          if (a_out < 0.0f)
            a_out = 0.0f;
          else if (a_out > 1.0f)
            a_out = 1.0f;
          float d_in = d_out + bth;
          float a_in = 0.5f - d_in;
          if (a_in < 0.0f)
            a_in = 0.0f;
          else if (a_in > 1.0f)
            a_in = 1.0f;
          uint16_t inside = c_cavity;
          if (fw > 0) {
            float d_f = rbox_dist((float)px, (float)py, fcx, cy, fhw, fhh, fcr);
            float a_f = 0.5f - d_f;
            if (a_f > 0.0f) {
              if (a_f > 1.0f)
                a_f = 1.0f;
              inside = blend565(c_cavity, c_fill, a_f);
            }
          }
          uint16_t body = blend565(c_border, inside, a_in);
          col = blend565(c_bg, body, a_out);
        } else {
          float d_nub =
              rbox_dist((float)px, (float)py, ncx, ncy, 1.3f, 3.8f, 1.3f);
          if (d_nub < 1.0f) {
            float a_n = 0.5f - d_nub;
            if (a_n > 0.0f) {
              if (a_n > 1.0f)
                a_n = 1.0f;
              col = blend565(c_bg, c_border, a_n);
            }
          }
        }
        if (col != c_bg)
          g_top[(size_t)py * TOPW + px] = sw16(col);
      }
    }

    // 2) 充电中：电池中央画一枚精致白色小闪电（7×10）
    if (charging) {
      static const uint8_t BOLT[10] = {0x08, 0x0C, 0x18, 0x38, 0x7F,
                                       0x3E, 0x1C, 0x18, 0x30, 0x20};
      int lx = bx + (bw - 7) / 2, ly = by + (bh - 10) / 2;
      for (int gy = 0; gy < 10; gy++)
        for (int gx = 0; gx < 7; gx++)
          if (BOLT[gy] & (0x40 >> gx))
            g_top[(size_t)(ly + gy) * TOPW + (lx + gx)] = 0xFFFF;
    }

    // 3) 右侧百分比数字（10×14 居中对齐）
    int tx = bx + bw + 5 + gap;
    int ty = (TOPH - 14) / 2;
    for (int i = 0; i < len; i++)
      draw_mini_glyph(g_top, TOPW, TOPH, tx + i * 12, ty, txt[i], c_text);
  }
  blit_psram(g_top, TOPX, TOPY, TOPW, TOPH);
}

// 顶部触摸解锁进度条：frac<=0 清除；0<frac<=1 在 g_top 中居中画 96×6 胶囊进度条
static void draw_unlock_bar(float frac) {
  memset(g_top, 0x00, (size_t)TOPW * TOPH * 2);
  if (frac > 0.0f) {
    if (frac > 1.0f)
      frac = 1.0f;
    const int bar_w = 96, bar_h = 6;
    const int bx = (TOPW - bar_w) / 2, by = (TOPH - bar_h) / 2;
    const float cx = bx + (bar_w - 1) * 0.5f, cy = by + (bar_h - 1) * 0.5f;
    const float hwf = (bar_w - 1) * 0.5f, hhf = (bar_h - 1) * 0.5f;
    const uint16_t track = sw16(0x2146); // #222834 暗底轨
    const uint16_t fill = sw16(0x3DFF);  // #38BDF8 青色进度
    const int fw = (int)(bar_w * frac + 0.5f);
    for (int yy = 0; yy < bar_h; yy++) {
      int py = by + yy;
      for (int xx = 0; xx < bar_w; xx++) {
        int px = bx + xx;
        if (rbox_dist((float)px, (float)py, cx, cy, hwf, hhf, hhf) <= 0.25f)
          g_top[(size_t)py * TOPW + px] = (xx < fw) ? fill : track;
      }
    }
  }
  blit_psram(g_top, TOPX, TOPY, TOPW, TOPH);
}

// 数值页底部：RSRP 趋势折线（手搓，RMIN..RMAX 映射到图高；-90 grin
// 阈值画虚线参考）
static void draw_sig_chart(uint16_t *buf) {
  const int cx = 16, cw = 346, cy = 158, ch = 54; // 图区（局部坐标）
  const int RMIN = -120, RMAX = -60;              // RSRP 映射范围(dBm)
  const uint16_t AX = sw16(0x4208);               // 暗灰轴
  const uint16_t REF = sw16(0x3A49);              // 暗参考线
  const uint16_t LN = 0xFFFF;                     // 白折线

  for (int x = 0; x < cw; x++) { // 顶/底轴
    buf[(size_t)cy * RW + cx + x] = AX;
    buf[(size_t)(cy + ch) * RW + cx + x] = AX;
  }
  int yref = cy + ch - (-90 - RMIN) * ch / (RMAX - RMIN); // -90 阈值虚线
  if (yref > cy && yref < cy + ch)
    for (int x = 0; x < cw; x += 5)
      buf[(size_t)yref * RW + cx + x] = REF;

  int cnt = g_sig_cnt;
  if (cnt < 2)
    return;
  int prev_y = -1;
  for (int px = 0; px < cw; px++) {
    float f = (float)px * (cnt - 1) / (cw - 1);
    int i0 = (int)f;
    float fr = f - i0;
    int k0 = (g_sig_head - cnt + i0 + 2 * SIG_HIST_N) % SIG_HIST_N;
    int k1 = (k0 + 1) % SIG_HIST_N;
    float v = g_sig_hist[k0] * (1 - fr) + g_sig_hist[k1] * fr;
    if (v < RMIN)
      v = RMIN;
    else if (v > RMAX)
      v = RMAX;
    int y = cy + ch - (int)((v - RMIN) * ch / (RMAX - RMIN));
    if (y < cy)
      y = cy;
    else if (y > cy + ch)
      y = cy + ch;
    int y0 = (prev_y < 0) ? y : prev_y, y1 = y; // 补纵向间隙，陡变不断线
    if (y0 > y1) {
      int t = y0;
      y0 = y1;
      y1 = t;
    }
    for (int yy = y0; yy <= y1; yy++)
      buf[(size_t)yy * RW + cx + px] = LN;
    prev_y = y;
  }
}

// 数值页：标题(含版本号) + 蜂窝指标 + RSRP 趋势图，画进脸区域缓冲后整块推屏
static void draw_stats_page(void) {
  uint16_t *buf = g_face;
  memset(buf, 0x00, (size_t)RW * RH * 2);
  const uint16_t W = 0xFFFF;       // 白（字节序对称）
  const uint16_t C = sw16(0x07FF); // 青（标题）
  char s[48];
  int x = 16, y = 4, lh = FONT_H + 5;

  snprintf(s, sizeof s, "模拟太 " FW_VER_FMT, FW_VER_ARGS);
  draw_text(buf, RW, RH, x, y, s, C);
  y += lh + 2;
  snprintf(s, sizeof s, "RSRP %d  SINR %d", g_stat.rsrp, g_stat.sinr);
  draw_text(buf, RW, RH, x, y, s, W);
  y += lh;
  snprintf(s, sizeof s, "载波 %dCC  B%s", g_stat.band_count,
           g_stat.band[0] ? g_stat.band : "?");
  draw_text(buf, RW, RH, x, y, s, W);
  y += lh;
  snprintf(s, sizeof s, "↓%ldk ↑%ldk", g_stat.dl / 1000, g_stat.ul / 1000);
  draw_text(buf, RW, RH, x, y, s, W);
  y += lh;
  snprintf(s, sizeof s, "%s %d℃ 电%d%%", g_stat.mode[0] ? g_stat.mode : "?",
           g_stat.temp, g_batt);
  draw_text(buf, RW, RH, x, y, s, W);

  draw_sig_chart(buf); // 底部 RSRP 趋势

  blit_psram(buf, RX0, RY0, RW, RH);
}

static const co5300_lcd_init_cmd_t lcd_init_cmds[] = {
    {0xFE, (uint8_t[]){0x20}, 1, 0},
    {0x19, (uint8_t[]){0x10}, 1, 0},
    {0x1C, (uint8_t[]){0xA0}, 1, 0},
    {0xFE, (uint8_t[]){0x00}, 1, 0},
    {0xC4, (uint8_t[]){0x80}, 1, 0},
    {0x3A, (uint8_t[]){0x55}, 1, 0},
    {0x35, (uint8_t[]){0x00}, 1, 0},
    {0x53, (uint8_t[]){0x20}, 1, 0},
    {0x51, (uint8_t[]){0xFF}, 1, 0},
    {0x63, (uint8_t[]){0xFF}, 1, 0},
    {0x2A, (uint8_t[]){0x00, 0x06, 0x01, 0xD7}, 4, 0},
    {0x2B, (uint8_t[]){0x00, 0x00, 0x01, 0xD1}, 4, 600},
    {0x11, NULL, 0, 600},
    {0x29, NULL, 0, 0},
};

static void panel_init(void) {
  s_blit_done = xSemaphoreCreateBinary();
  const spi_bus_config_t buscfg =
      CO5300_PANEL_BUS_QSPI_CONFIG(PIN_LCD_PCLK, PIN_LCD_D0, PIN_LCD_D1,
                                   PIN_LCD_D2, PIN_LCD_D3, LCD_W * LCD_H * 2);
  ESP_ERROR_CHECK(spi_bus_initialize(LCD_HOST, &buscfg, SPI_DMA_CH_AUTO));

  esp_lcd_panel_io_handle_t io = NULL;
  esp_lcd_panel_io_spi_config_t io_config =
      CO5300_PANEL_IO_QSPI_CONFIG(PIN_LCD_CS, on_color_done, NULL);
  io_config.pclk_hz =
      80 * 1000 * 1000; // 80 MHz QSPI（默认 40MHz，翻倍推屏带宽！）
  ESP_ERROR_CHECK(esp_lcd_new_panel_io_spi((esp_lcd_spi_bus_handle_t)LCD_HOST,
                                           &io_config, &io));

  co5300_vendor_config_t vendor_config = {
      .init_cmds = lcd_init_cmds,
      .init_cmds_size = sizeof(lcd_init_cmds) / sizeof(lcd_init_cmds[0]),
      .flags = {.use_qspi_interface = 1},
  };
  const esp_lcd_panel_dev_config_t panel_config = {
      .reset_gpio_num = PIN_LCD_RST,
      .rgb_ele_order = LCD_RGB_ELEMENT_ORDER_RGB,
      .bits_per_pixel = 16,
      .vendor_config = &vendor_config,
  };
  ESP_ERROR_CHECK(esp_lcd_new_panel_co5300(io, &panel_config, &s_panel));
  ESP_ERROR_CHECK(esp_lcd_panel_reset(s_panel));
  ESP_ERROR_CHECK(esp_lcd_panel_init(s_panel));
  ESP_ERROR_CHECK(esp_lcd_panel_set_gap(s_panel, LCD_X_GAP, LCD_Y_GAP));
  ESP_ERROR_CHECK(esp_lcd_panel_disp_on_off(s_panel, true));
  esp_lcd_panel_co5300_set_brightness(s_panel, 100);
  ESP_LOGI(TAG, "panel 就绪");
}

// ── 公开接口 ──
void display_clear(void) {
  memset(g_chunk[0], 0x00, (size_t)LCD_W * FACE_CHUNK * 2);
  for (int y = 0; y < LCD_H; y += FACE_CHUNK) {
    const int rows = (y + FACE_CHUNK <= LCD_H) ? FACE_CHUNK : (LCD_H - y);
    safe_blit(0, y, LCD_W, y + rows, g_chunk[0]);
  }
}

bool display_init(void) {
  panel_init();
  // 渲染目标放 PSRAM；只有 g_chunk[0/1]（乒乓推屏小缓冲）占内部 DMA RAM → WiFi
  // 满载也不爆
  g_face = heap_caps_malloc((size_t)RW * RH * 2, MALLOC_CAP_SPIRAM);
  g_bub = heap_caps_malloc((size_t)LCD_W * BUB_H * 2, MALLOC_CAP_SPIRAM);
  g_top = heap_caps_malloc((size_t)TOPW * TOPH * 2, MALLOC_CAP_SPIRAM);
  g_holo = heap_caps_malloc((size_t)LCD_W * LCD_H * 2, MALLOC_CAP_SPIRAM);
  g_chunk[0] = heap_caps_malloc((size_t)LCD_W * FACE_CHUNK * 2,
                                MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  g_chunk[1] = heap_caps_malloc((size_t)LCD_W * FACE_CHUNK * 2,
                                MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
  if (!g_face || !g_bub || !g_top || !g_holo || !g_chunk[0] || !g_chunk[1]) {
    ESP_LOGE(TAG, "缓冲分配失败");
    return false;
  }
  memset(g_bub, 0x00, (size_t)LCD_W * BUB_H * 2);
  display_clear();
  return true;
}

void display_face(const mood_t *m, int t, float by, float gx, float openK) {
  if (s_was_rotated) {
    s_was_rotated = false;
    // 清理旋转/Cyn 全宽框落在 g_face 外侧的残余像素（不覆盖气泡区，避免闪烁）
    memset(g_chunk[0], 0x00, (size_t)LCD_W * FACE_CHUNK * 2);
    for (int y = 53; y < RY0; y += FACE_CHUNK) {
      int rows = (y + FACE_CHUNK <= RY0) ? FACE_CHUNK : (RY0 - y);
      safe_blit(0, y, LCD_W, y + rows, g_chunk[0]);
    }
    for (int y = RY0; y < RY0 + RH; y += FACE_CHUNK) {
      int rows = (y + FACE_CHUNK <= RY0 + RH) ? FACE_CHUNK : (RY0 + RH - y);
      safe_blit(0, y, RX0, y + rows, g_chunk[0]);
      safe_blit(RX0 + RW, y, LCD_W, y + rows, g_chunk[0]);
    }
    if (RY0 + RH < BUB_Y0)
      safe_blit(0, RY0 + RH, LCD_W, BUB_Y0, g_chunk[0]);
    blit_psram(g_bub, 0, BUB_Y0, LCD_W, BUB_H);
    if (BUB_Y0 + BUB_H < 413)
      safe_blit(0, BUB_Y0 + BUB_H, LCD_W, 413, g_chunk[0]);
  }
  draw_face_frame(m, t, by, gx, openK, true);
  static int n = 0;
  if ((n++ % 30) == 0)
    ESP_LOGI(TAG, "frame [%s]: 总 %lldms (渲染%lld+推屏%lld)", m->name,
             g_render_us / 1000 + g_blit_us / 1000, g_render_us / 1000,
             g_blit_us / 1000);
}

// 在 360×360 姿态缓冲上画抗锯齿/粗线段（供 Absolute Solver 三轴符号与金色 X
// 杀戮眼用）
static void pose_line(uint16_t *buf, int bw, int bh, int x0, int y0, int x1,
                      int y1, uint16_t col_sw, int thick) {
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy, half = thick / 2;
  while (1) {
    for (int oy = -half; oy <= half; oy++) {
      int py = y0 + oy;
      if ((unsigned)py >= (unsigned)bh)
        continue;
      uint16_t *row = buf + (size_t)py * bw;
      for (int ox = -half; ox <= half; ox++) {
        int px = x0 + ox;
        if ((unsigned)px < (unsigned)bw)
          row[px] = col_sw;
      }
    }
    if (x0 == x1 && y0 == y1)
      break;
    int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

// 绘制旋转的金色 Absolute Solver 符号（六边形核心 + 3 条 120° 菱形箭头操纵轴 +
// 辉光）
static void pose_draw_solver(uint16_t *buf, int bw, int bh, float cx, float cy,
                             float r, float rot) {
  const uint16_t c_aura = sw16(0xA440); // 暗金辉光 #A48800
  const uint16_t c_gold = sw16(0xFEE6); // 亮琥珀金 #FFDD33
  const uint16_t c_core = sw16(0xFFDC); // 淡金白芯 #FFF9E0

  // 两遍绘制：先粗暗金辉光，再细亮金本体
  for (int pass = 0; pass < 2; pass++) {
    uint16_t col = (pass == 0) ? c_aura : c_gold;
    int th = (pass == 0) ? 9 : 4;
    // 1) 外六边形
    int vx[6], vy[6];
    for (int i = 0; i < 6; i++) {
      float a = rot + (float)i * 1.0471976f - 0.5235988f;
      vx[i] = (int)lroundf(cx + cosf(a) * r * 0.44f);
      vy[i] = (int)lroundf(cy + sinf(a) * r * 0.44f);
    }
    for (int i = 0; i < 6; i++)
      pose_line(buf, bw, bh, vx[i], vy[i], vx[(i + 1) % 6], vy[(i + 1) % 6],
                col, th);

    // 2) 三条 120° 放射操纵轴 + 菱形箭头端 + 横杠刻度
    for (int i = 0; i < 3; i++) {
      float a = rot + (float)i * 2.0943951f - 1.5707963f;
      float ca = cosf(a), sa = sinf(a);
      float px = -sa, py = ca; // 法向量
      int x0 = (int)lroundf(cx + ca * r * 0.44f),
          y0 = (int)lroundf(cy + sa * r * 0.44f);
      int x1 = (int)lroundf(cx + ca * r * 0.90f),
          y1 = (int)lroundf(cy + sa * r * 0.90f);
      int xt = (int)lroundf(cx + ca * r * 1.15f),
          yt = (int)lroundf(cy + sa * r * 1.15f);
      int xl = (int)lroundf(cx + ca * r * 0.78f + px * r * 0.20f);
      int yl = (int)lroundf(cy + sa * r * 0.78f + py * r * 0.20f);
      int xr = (int)lroundf(cx + ca * r * 0.78f - px * r * 0.20f);
      int yr = (int)lroundf(cy + sa * r * 0.78f - py * r * 0.20f);
      pose_line(buf, bw, bh, x0, y0, x1, y1, col, th);
      pose_line(buf, bw, bh, xt, yt, xl, yl, col, th);
      pose_line(buf, bw, bh, xt, yt, xr, yr, col, th);
      pose_line(buf, bw, bh, xl, yl, x1, y1, col, th);
      pose_line(buf, bw, bh, xr, yr, x1, y1, col, th);
      // 轴中段小横杠
      int tx0 = (int)lroundf(cx + ca * r * 0.64f + px * r * 0.14f);
      int ty0 = (int)lroundf(cy + sa * r * 0.64f + py * r * 0.14f);
      int tx1 = (int)lroundf(cx + ca * r * 0.64f - px * r * 0.14f);
      int ty1 = (int)lroundf(cy + sa * r * 0.64f - py * r * 0.14f);
      pose_line(buf, bw, bh, tx0, ty0, tx1, ty1, col, th > 3 ? th - 1 : 3);
    }
  }

  // 3) 中心实心亮金白小核
  int ir = (int)(r * 0.18f);
  for (int dy = -ir; dy <= ir; dy++) {
    int py = (int)lroundf(cy) + dy;
    if ((unsigned)py >= (unsigned)bh)
      continue;
    uint16_t *row = buf + (size_t)py * bw;
    for (int dx = -ir; dx <= ir; dx++) {
      if (dx * dx + dy * dy <= ir * ir) {
        int px = (int)lroundf(cx) + dx;
        if ((unsigned)px < (unsigned)bw)
          row[px] = c_core;
      }
    }
  }
}

// 360° 指南针自平衡 + NOMI 微动作 + Cyn (Absolute Solver) 模式
void display_face_pose(const mood_t *m, int t, float by, float gx, float openK,
                       const face_pose_t *pose) {
  if (!pose ||
      (!pose->cyn_mode && fabsf(pose->roll) < 0.018f && pose->wink_side == 0 &&
       fabsf(pose->eye_dy_asym) < 0.5f && fabsf(pose->eye_scale_asym) < 0.01f &&
       fabsf(pose->scale_y - 1.0f) < 0.01f)) {
    display_face(m, t, by, gx, openK);
    return;
  }

  const int64_t tr0 = esp_timer_get_time();
  const int PX0 = 0, PY0 = 53, PW = LCD_W, PH = 360;
  const float ca = cosf(pose->roll), sa = sinf(pose->roll);
  const float glow = m->glow > 1.0f ? m->glow : 1.0f;
  const float inv_glow = 1.0f / glow;
  const float sy =
      (pose->scale_y > 0.5f && pose->scale_y < 1.5f) ? pose->scale_y : 1.0f;

  // 预计算 64 级光晕 LUT + 8 级染边 LUT
  const float gr = 31.0f * m->glow_r, gg = 63.0f * m->glow_g,
              gb = 31.0f * m->glow_b;
  uint16_t glow_lut[65];
  for (int i = 0; i <= 64; i++) {
    float gi = 1.0f - (float)i * (1.0f / 64.0f);
    gi *= gi;
    int R = (int)(gr * gi);
    if (R > 31)
      R = 31;
    int G = (int)(gg * gi);
    if (G > 63)
      G = 63;
    int B = (int)(gb * gi);
    if (B > 31)
      B = 31;
    glow_lut[i] = sw16((uint16_t)((R << 11) | (G << 5) | B));
  }
  uint16_t rim_lut[9];
  for (int i = 0; i <= 8; i++) {
    float edge = (float)i * (2.0f / 8.0f) * 0.175f, inv = 1.0f - edge;
    int R = (int)(31.0f * inv + gr * edge);
    if (R > 31)
      R = 31;
    int G = (int)(63.0f * inv + gg * edge);
    if (G > 63)
      G = 63;
    int B = (int)(31.0f * inv + gb * edge);
    if (B > 31)
      B = 31;
    rim_lut[i] = sw16((uint16_t)((R << 11) | (G << 5) | B));
  }

  // 左右眼独立参数（支持 Wink / 大小眼 / 歪头错位 / 纵向弹跳）
  eye_shape_t shL = (pose->wink_side < 0) ? EYE_HAPPY : m->shape;
  eye_shape_t shR = (pose->wink_side > 0) ? EYE_HAPPY : m->shape;
  float scL = 1.0f + pose->eye_scale_asym, scR = 1.0f - pose->eye_scale_asym;
  float hwL = m->hw * scL, hwR = m->hw * scR;
  float hhL = (shL == EYE_HAPPY ? 32.0f : m->hh) * scL * sy;
  float hhR = (shR == EYE_HAPPY ? 32.0f : m->hh) * scR * sy;
  bool fillL = (shL == EYE_ROUND || shL == EYE_WIDE || shL == EYE_STRAIN);
  bool fillR = (shR == EYE_ROUND || shR == EYE_WIDE || shR == EYE_STRAIN);
  if (fillL) {
    hhL *= openK;
    if (hhL < 3.0f)
      hhL = 3.0f;
  }
  if (fillR) {
    hhR *= openK;
    if (hhR < 3.0f)
      hhR = 3.0f;
  }

  const float exL = -(float)GAP + gx, exR = (float)GAP + gx;
  const float eyL = (float)(EYEY - CXC) + by + pose->eye_dy_asym;
  const float eyR = (float)(EYEY - CXC) + by - pose->eye_dy_asym;
  const float max_hw = hwL > hwR ? hwL : hwR;
  const float max_hh = hhL > hhR ? hhL : hhR;
  const float bbx = max_hw + glow + 4.0f;
  const float bby = max_hh + glow + 10.0f;

  // 旋转框内局部坐标渲染进 g_holo（按 360×360 紧密矩形写入）
  if (pose->cyn_mode && pose->cyn_x_flash) {
    // Murder Drone 招牌大号金色 X 杀戮眼闪现
    memset(g_holo, 0x00, (size_t)PW * PH * 2);
    const float cx =
        (float)(CXC - PX0) + gx * ca + ((float)(EYEY - CXC) + by) * sa;
    const float cy =
        (float)(CXC - PY0) - gx * sa + ((float)(EYEY - CXC) + by) * ca;
    const float wx = 78.0f, hy = 52.0f;
    int x1 = (int)lroundf(cx + (-wx) * ca + (-hy) * sa),
        y1 = (int)lroundf(cy - (-wx) * sa + (-hy) * ca);
    int x2 = (int)lroundf(cx + (wx)*ca + (hy)*sa),
        y2 = (int)lroundf(cy - (wx)*sa + (hy)*ca);
    int x3 = (int)lroundf(cx + (wx)*ca + (-hy) * sa),
        y3 = (int)lroundf(cy - (wx)*sa + (-hy) * ca);
    int x4 = (int)lroundf(cx + (-wx) * ca + (hy)*sa),
        y4 = (int)lroundf(cy - (-wx) * sa + (hy)*ca);
    pose_line(g_holo, PW, PH, x1, y1, x2, y2, sw16(0xA440), 20);
    pose_line(g_holo, PW, PH, x3, y3, x4, y4, sw16(0xA440), 20);
    pose_line(g_holo, PW, PH, x1, y1, x2, y2, sw16(0xFEE6), 12);
    pose_line(g_holo, PW, PH, x3, y3, x4, y4, sw16(0xFEE6), 12);
  } else {
    memset(g_holo, 0x00, (size_t)PW * PH * 2);
    for (int ry = 0; ry < PH; ry++) {
      uint16_t *out = g_holo + (size_t)ry * PW;
      const float dy = (float)(PY0 + ry - CXC);
      for (int rx = 53; rx < 413; rx++) {
        const float dx = (float)(PX0 + rx - CXC);
        const float lx = dx * ca - dy * sa;
        const float ly = dx * sa + dy * ca;
        const bool is_left = (lx < gx);
        // Cyn 模式非摸头时，右眼留给旋转的 Absolute Solver 符号
        if (pose->cyn_mode && !is_left && m->shape != EYE_HAPPY) {
          out[rx] = 0x0000;
          continue;
        }
        const float ex = is_left ? exL : exR;
        const float ey = is_left ? eyL : eyR;
        if (fabsf(lx - ex) > bbx || fabsf(ly - ey) > bby) {
          out[rx] = 0x0000;
          continue;
        }
        const float d = eye_sdf(is_left ? shL : shR, lx, ly, ex, ey,
                                is_left ? hwL : hwR, is_left ? hhL : hhR);
        if (d >= glow) {
          out[rx] = 0x0000;
          continue;
        }
        if (d <= -2.0f)
          out[rx] = 0xFFFF;
        else if (d <= 0.0f) {
          int idx = (int)((d + 2.0f) * 4.0f);
          out[rx] = rim_lut[idx < 0 ? 0 : (idx > 8 ? 8 : idx)];
        } else {
          int idx = (int)(d * inv_glow * 64.0f);
          out[rx] = glow_lut[idx > 64 ? 64 : idx];
        }
      }
    }
    // Cyn 独眼：在右眼位置叠加旋转的金色 Absolute Solver 符号
    if (pose->cyn_mode && m->shape != EYE_HAPPY) {
      float sx = (float)(CXC - PX0) + exR * ca + eyR * sa;
      float sy_c = (float)(CXC - PY0) - exR * sa + eyR * ca;
      pose_draw_solver(g_holo, PW, PH, sx, sy_c, 42.0f,
                       pose->cyn_angle - pose->roll);
    }
  }

  // Cyn 水平扫描线故障抖动条纹（贯通 466 全屏宽度）
  if (pose->cyn_mode && pose->cyn_glitch) {
    uint32_t seed = (uint32_t)(t * 2654435761U);
    for (int i = 0; i < 4; i++) {
      seed = seed * 1664525U + 1013904223U;
      int gy = 20 + (int)(seed % 310);
      int gh = 3 + (int)((seed >> 8) % 6);
      uint16_t gc = (i & 1) ? 0x0000 : sw16(0x6300);
      for (int r = 0; r < gh && gy + r < PH; r++)
        for (int x = 0; x < PW; x++)
          g_holo[(size_t)(gy + r) * PW + x] = gc;
    }
  }

  // 旋转后的腮红（局部坐标正旋转回屏幕坐标）
  const float blush_k =
      (s_blush_amt >= 0.0f) ? s_blush_amt : (m->blush ? 1.0f : 0.0f);
  if (blush_k > 0.01f) {
    const float blush_rad =
        26.0f + (blush_k > 1.0f ? (blush_k - 1.0f) * 8.0f : 0.0f);
    const float R2 = blush_rad * blush_rad, inv_R = 1.0f / blush_rad;
    const float bl_lx[2] = {exL - hwL * 0.15f, exR + hwR * 0.15f};
    const float bl_ly[2] = {eyL + hhL + glow * 0.5f + 8.0f,
                            eyR + hhR + glow * 0.5f + 8.0f};
    for (int side = 0; side < 2; side++) {
      float sx = (float)CXC + bl_lx[side] * ca + bl_ly[side] * sa;
      float sy_c = (float)CXC - bl_lx[side] * sa + bl_ly[side] * ca;
      int x0 = (int)(sx - blush_rad) - PX0,
          x1 = (int)(sx + blush_rad) - PX0 + 1;
      int y0 = (int)(sy_c - blush_rad) - PY0,
          y1 = (int)(sy_c + blush_rad) - PY0 + 1;
      if (x0 < 0)
        x0 = 0;
      if (x1 > PW)
        x1 = PW;
      if (y0 < 0)
        y0 = 0;
      if (y1 > PH)
        y1 = PH;
      for (int y = y0; y < y1; y++) {
        float ddy = (float)(PY0 + y) - sy_c, ddy2 = ddy * ddy;
        uint16_t *row = g_holo + (size_t)y * PW;
        for (int x = x0; x < x1; x++) {
          float ddx = (float)(PX0 + x) - sx;
          float rr = ddx * ddx + ddy2;
          if (rr >= R2)
            continue;
          uint16_t cur = sw16(row[x]);
          if (cur == 0xFFFF)
            continue;
          float bi = 1.0f - fast_sqrtf(rr) * inv_R;
          bi = bi * bi * blush_k;
          int cR = ((cur >> 11) & 31) + (int)(14.0f * bi);
          if (cR > 31)
            cR = 31;
          int cG = ((cur >> 5) & 63) + (int)(4.0f * bi);
          if (cG > 63)
            cG = 63;
          int cB = (cur & 31) + (int)(5.0f * bi);
          if (cB > 31)
            cB = 31;
          row[x] = sw16((uint16_t)((cR << 11) | (cG << 5) | cB));
        }
      }
    }
  }

  // 合成底部气泡层（避免旋转/Cyn 整块推屏覆盖 BUB_Y0..412 导致气泡闪烁）
  for (int by_i = 0; by_i < BUB_H; by_i++) {
    int dst_y = BUB_Y0 + by_i - PY0;
    if (dst_y < 0 || dst_y >= PH)
      continue;
    const uint16_t *src = g_bub + (size_t)by_i * LCD_W;
    uint16_t *dst = g_holo + (size_t)dst_y * PW;
    for (int bx_i = 0; bx_i < LCD_W; bx_i++) {
      uint16_t p = src[bx_i];
      if (p)
        dst[bx_i] = p;
    }
  }

  const int64_t tr1 = esp_timer_get_time();
  blit_psram(g_holo, PX0, PY0, PW, PH);
  s_was_rotated = true;
  g_render_us = tr1 - tr0;
  g_blit_us = esp_timer_get_time() - tr1;
}

void display_set_blush(float amt) { s_blush_amt = amt; }

void display_face_buf(const mood_t *m, int t, float by, float gx, float openK) {
  draw_face_frame(m, t, by, gx, openK, false);
}

void display_bubble(const char *s) { draw_bubble(s); }
void display_battery(int pct, bool charging) { draw_battery(pct, charging); }
void display_unlock_bar(float frac) { draw_unlock_bar(frac); }
void display_stats(void) { draw_stats_page(); }
void display_brightness(int pct) {
  esp_lcd_panel_co5300_set_brightness(s_panel, pct);
}

// 媒体页：raw 必须是 LCD_W×LCD_H 的 RGB565（已按面板字节序大端烤好）→
// 直接整屏推
bool display_image(const uint8_t *raw, size_t len) {
  if (len != (size_t)LCD_W * LCD_H * 2) {
    ESP_LOGW(TAG, "图尺寸不符 %u 字节", (unsigned)len);
    return false;
  }
  blit_psram((const uint16_t *)raw, 0, 0, LCD_W, LCD_H);
  return true;
}

// 把 w×h 的 RGB565 块推到屏 (x,y)（媒体页逐帧用）
void display_blit(const uint8_t *px, int x, int y, int w, int h) {
  blit_psram((const uint16_t *)px, x, y, w, h);
}

// 把 w×h 帧最近邻 cover 放大到整屏 466×466 占满（短边铺满、长边居中裁切）
void display_blit_fit(const uint8_t *px, int w, int h) {
  const uint16_t *src = (const uint16_t *)px;
  // cover：缩放后两边都 ≥ 屏，按较紧的一边定（另一边溢出、中央裁切）
  int sw, sh;
  if ((long)w * LCD_H >= (long)h * LCD_W) {
    sh = LCD_H;
    sw = (int)((long)w * LCD_H / h);
  } // 高顶满
  else {
    sw = LCD_W;
    sh = (int)((long)h * LCD_W / w);
  }                                                     // 宽顶满
  int offx = (LCD_W - sw) / 2, offy = (LCD_H - sh) / 2; // ≤0：溢出从屏外开始
  static int sxlut[LCD_W];
  for (int ox = 0; ox < LCD_W; ox++) { // 输出整屏 466 列
    int sx = (ox - offx) * w / sw;
    if (sx < 0)
      sx = 0;
    else if (sx >= w)
      sx = w - 1;
    sxlut[ox] = sx;
  }
  for (int oy0 = 0; oy0 < LCD_H; oy0 += FACE_CHUNK) {
    int rows = (oy0 + FACE_CHUNK <= LCD_H) ? FACE_CHUNK : (LCD_H - oy0);
    for (int r = 0; r < rows; r++) {
      int sy = (oy0 + r - offy) * h / sh;
      if (sy < 0)
        sy = 0;
      else if (sy >= h)
        sy = h - 1;
      const uint16_t *srow = src + (size_t)sy * w;
      uint16_t *drow = g_chunk[0] + (size_t)r * LCD_W;
      for (int ox = 0; ox < LCD_W; ox++)
        drow[ox] = srow[sxlut[ox]];
    }
    safe_blit(0, oy0, LCD_W, oy0 + rows, g_chunk[0]);
  }
}

// 13×11 像素心点阵（星露谷风：粗描边 + 红填充 + 高光）。1=填充
#define HW 13
#define HH 11
static const uint8_t HEART[HH][HW] = {
    {0, 0, 1, 1, 1, 0, 0, 0, 1, 1, 1, 0, 0},
    {0, 1, 1, 1, 1, 1, 0, 1, 1, 1, 1, 1, 0},
    {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
    {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
    {1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1},
    {0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0},
    {0, 0, 1, 1, 1, 1, 1, 1, 1, 1, 1, 0, 0},
    {0, 0, 0, 1, 1, 1, 1, 1, 1, 1, 0, 0, 0},
    {0, 0, 0, 0, 1, 1, 1, 1, 1, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 1, 1, 1, 0, 0, 0, 0, 0},
    {0, 0, 0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0},
};

// 画一颗像素心：每格放大 cs×cs；空格但邻填充=描边，左上两格=高光
static void draw_pixheart(uint16_t *buf, int stride, int hgt, int ox, int oy,
                          int cs) {
  const uint16_t fill = sw16((28 << 11) | (10 << 5) | 8);   // 亮红
  const uint16_t outl = sw16((12 << 11) | (4 << 5) | 5);    // 深红描边
  const uint16_t shine = sw16((31 << 11) | (47 << 5) | 25); // 浅粉高光
  for (int gy = 0; gy < HH; gy++) {
    for (int gx = 0; gx < HW; gx++) {
      uint16_t col;
      if (HEART[gy][gx]) {
        col = ((gy == 1 && (gx == 3 || gx == 4)) || (gy == 2 && gx == 3))
                  ? shine
                  : fill;
      } else {
        int nb = (gy > 0 && HEART[gy - 1][gx]) ||
                 (gy < HH - 1 && HEART[gy + 1][gx]) ||
                 (gx > 0 && HEART[gy][gx - 1]) ||
                 (gx < HW - 1 && HEART[gy][gx + 1]);
        if (!nb)
          continue;
        col = outl;
      }
      for (int py = 0; py < cs; py++)
        for (int px = 0; px < cs; px++) {
          int X = ox + gx * cs + px, Y = oy + gy * cs + py;
          if (X >= 0 && X < stride && Y >= 0 && Y < hgt)
            buf[(size_t)Y * stride + X] = col;
        }
    }
  }
}

// 摸头时气泡带冒 n 颗像素心，轻轻上下飘（星露谷摸小动物那种）
void display_hearts(int n, float phase) {
  memset(g_bub, 0x00, (size_t)LCD_W * BUB_H * 2);
  if (n < 1)
    n = 1;
  else if (n > 3)
    n = 3;
  const int cs = 4, hw = HW * cs, hh = HH * cs, sp = hw + 24;
  const int x0 = LCD_W / 2 - ((n - 1) * sp + hw) / 2;
  for (int i = 0; i < n; i++) {
    int bob = (int)(3.0f * sinf(phase + i * 1.6f)); // 上下飘
    draw_pixheart(g_bub, LCD_W, BUB_H, x0 + i * sp, (BUB_H - hh) / 2 - bob, cs);
  }
  blit_psram(g_bub, 0, BUB_Y0, LCD_W, BUB_H);
}

// 设置页：标题 + 亮度滑块 + 刷新按钮 + WiFi 信息（手搓，画进脸区域缓冲）
// 控件局部坐标（与 main 的命中检测一致）：滑块 track x20..358 y64..78；按钮
// x90..288 y96..134
void display_settings(int bright, const char *ssid, const char *ip, int rssi,
                      int btn_hot) {
  uint16_t *buf = g_face;
  memset(buf, 0x00, (size_t)RW * RH * 2);
  const uint16_t W = 0xFFFF, C = sw16(0x07FF);
  char s[48];

  draw_text(buf, RW, RH, (RW - text_width("设置")) / 2, 2, "设置", C);
  snprintf(s, sizeof s, "亮度  %d%%", bright);
  draw_text(buf, RW, RH, 20, 34, s, W);

  // 滑块：底轨 + 填充 + 圆钮
  const int tx0 = 20, tw = RW - 40, ty = 64, th = 14;
  const uint16_t trackc = sw16(0x4208), fillc = sw16(0x07FF);
  for (int y = ty; y < ty + th; y++)
    for (int x = tx0; x < tx0 + tw; x++)
      buf[(size_t)y * RW + x] = trackc;
  int fw = tw * bright / 100;
  for (int y = ty; y < ty + th; y++)
    for (int x = tx0; x < tx0 + fw; x++)
      buf[(size_t)y * RW + x] = fillc;
  int kx = tx0 + fw, ky = ty + th / 2, kr = 11;
  for (int y = ky - kr; y <= ky + kr; y++)
    for (int x = kx - kr; x <= kx + kr; x++) {
      int dx = x - kx, dy = y - ky;
      if (dx * dx + dy * dy <= kr * kr && x >= 0 && x < RW && y >= 0 && y < RH)
        buf[(size_t)y * RW + x] = W;
    }

  // 按钮
  const int bx = 90, by = 96, bw = RW - 180, bh = 38;
  const uint16_t bc = btn_hot ? sw16(0x07E0) : sw16(0x39C7);
  for (int y = by; y < by + bh; y++)
    for (int x = bx; x < bx + bw; x++)
      buf[(size_t)y * RW + x] = bc;
  draw_text(buf, RW, RH, bx + (bw - text_width("刷新吧唧")) / 2,
            by + (bh - FONT_H) / 2, "刷新吧唧", btn_hot ? sw16(0) : W);

  // WiFi 信息
  snprintf(s, sizeof s, "WiFi %s", ssid[0] ? ssid : "-");
  draw_text(buf, RW, RH, 20, 146, s, W);
  snprintf(s, sizeof s, "IP   %s", ip[0] ? ip : "-");
  draw_text(buf, RW, RH, 20, 172, s, W);
  snprintf(s, sizeof s, "信号 %d dBm", rssi);
  draw_text(buf, RW, RH, 20, 198, s, W);

  blit_psram(buf, RX0, RY0, RW, RH);
}

// 【调试】触摸校准：在固件以为的触点处画红十字 + 显示原始坐标（整屏）
void display_touchdot(int sx, int sy) {
  uint16_t *buf = g_face;
  memset(buf, 0x00, (size_t)RW * RH * 2);
  char s[40];
  snprintf(s, sizeof s, "T %d,%d", sx, sy);
  draw_text(buf, RW, RH, 8, 4, s, sw16(0x07FF));
  int lx = sx - RX0, ly = sy - RY0; // 转脸缓冲局部坐标
  const uint16_t R = sw16(0xF800);
  for (int d = -12; d <= 12; d++) {
    if (lx + d >= 0 && lx + d < RW && ly >= 0 && ly < RH)
      buf[(size_t)ly * RW + (lx + d)] = R;
    if (ly + d >= 0 && ly + d < RH && lx >= 0 && lx < RW)
      buf[(size_t)(ly + d) * RW + lx] = R;
  }
  blit_psram(buf, RX0, RY0, RW, RH);
}

// 设置页命中检测（屏幕坐标）：0=空白 1=滑块(*bright=该处亮度) 2=按钮
int display_settings_hit(int sx, int sy, int *bright) {
  int lx = sx - RX0, ly = sy - RY0;
  if (ly >= 54 && ly <= 90 && lx >= 8 && lx <= 358) {
    int b = (lx - 20) * 100 / 338;
    if (b < 0)
      b = 0;
    else if (b > 100)
      b = 100;
    if (bright)
      *bright = b;
    return 1;
  }
  if (lx >= 90 && lx <= 288 && ly >= 96 && ly <= 134)
    return 2;
  return 0;
}

// 屏中央一行白字（画进脸区域缓冲，居中）
void display_message(const char *s) {
  memset(g_face, 0x00, (size_t)RW * RH * 2);
  int w = text_width(s);
  draw_text(g_face, RW, RH, (RW - w) / 2, (RH - FONT_H) / 2, s, 0xFFFF);
  blit_psram(g_face, RX0, RY0, RW, RH);
}

// ═══════════════════════════════════════════════════════════════
//  高帧率整屏 PSRAM 合成：科幻开机动画 + 正面 2.5D 弧形全息台 + 哆啦A梦圆手
// ═══════════════════════════════════════════════════════════════

// 整数快速 RGB565 混合（a5 = 0..32，零浮点、黑底直写）
static inline uint16_t blend565_i(uint16_t bg_le, uint16_t fg_le, int a5) {
  if (a5 <= 0)
    return bg_le;
  if (a5 >= 32)
    return fg_le;
  int br = (bg_le >> 11) & 31, bgc = (bg_le >> 5) & 63, bb = bg_le & 31;
  int fr = (fg_le >> 11) & 31, fgc = (fg_le >> 5) & 63, fb = fg_le & 31;
  int r = br + (((fr - br) * a5) >> 5);
  int g = bgc + (((fgc - bgc) * a5) >> 5);
  int b = bb + (((fb - bb) * a5) >> 5);
  return (uint16_t)((r << 11) | (g << 5) | b);
}

static inline uint16_t scale565_sw(uint16_t fg_le, int a5) {
  if (a5 <= 0)
    return 0;
  if (a5 >= 32)
    return sw16(fg_le);
  int r = (((fg_le >> 11) & 31) * a5) >> 5;
  int g = (((fg_le >> 5) & 63) * a5) >> 5;
  int b = ((fg_le & 31) * a5) >> 5;
  return sw16((uint16_t)((r << 11) | (g << 5) | b));
}

static inline void holo_px_blend(int x, int y, uint16_t fg_le, float a) {
  if ((unsigned)x >= LCD_W || (unsigned)y >= LCD_H)
    return;
  int a5 = (int)(a * 32.0f);
  if (a5 <= 0)
    return;
  size_t idx = (size_t)y * LCD_W + x;
  if (a5 >= 32) {
    g_holo[idx] = sw16(fg_le);
    return;
  }
  uint16_t cur = g_holo[idx];
  if (cur == 0) {
    g_holo[idx] = scale565_sw(fg_le, a5);
    return;
  }
  g_holo[idx] = sw16(blend565_i(sw16(cur), fg_le, a5));
}

static void holo_line(int x0, int y0, int x1, int y1, uint16_t col_le,
                      int thick, float a) {
  int a5 = (int)(a * 32.0f);
  if (a5 <= 0)
    return;
  uint16_t solid = scale565_sw(col_le, a5);
  int dx = abs(x1 - x0), sx = x0 < x1 ? 1 : -1;
  int dy = -abs(y1 - y0), sy = y0 < y1 ? 1 : -1;
  int err = dx + dy;
  int half = thick / 2;
  while (1) {
    if (thick <= 1) {
      if ((unsigned)x0 < LCD_W && (unsigned)y0 < LCD_H)
        g_holo[(size_t)y0 * LCD_W + x0] = solid;
    } else {
      for (int oy = -half; oy <= half; oy++) {
        int py = y0 + oy;
        if ((unsigned)py >= LCD_H)
          continue;
        uint16_t *row = g_holo + (size_t)py * LCD_W;
        for (int ox = -half; ox <= half; ox++) {
          int px = x0 + ox;
          if ((unsigned)px < LCD_W)
            row[px] = solid;
        }
      }
    }
    if (x0 == x1 && y0 == y1)
      break;
    int e2 = 2 * err;
    if (e2 >= dy) {
      err += dy;
      x0 += sx;
    }
    if (e2 <= dx) {
      err += dx;
      y0 += sy;
    }
  }
}

// 快速实心圆角矩形（预计算字节序色值，纯顺序写 PSRAM，零读-改-写）
static void holo_fill_rrect(int x, int y, int w, int h, int r, uint16_t fill_le,
                            float fa, uint16_t bdr_le, float ba) {
  if (w <= 2 || h <= 2)
    return;
  if (r > w / 2)
    r = w / 2;
  if (r > h / 2)
    r = h / 2;
  const int r2 = r * r;
  const int ri2 = (r > 2) ? (r - 2) * (r - 2) : 0;
  const int fa5 = (int)(fa * 32.0f), ba5 = (int)(ba * 32.0f);
  const uint16_t f_sw = scale565_sw(fill_le, fa5);
  const uint16_t b_sw = scale565_sw(bdr_le, ba5);
  for (int yy = 0; yy < h; yy++) {
    int py = y + yy;
    if ((unsigned)py >= LCD_H)
      continue;
    uint16_t *row = g_holo + (size_t)py * LCD_W;
    int dy = (yy < r) ? (r - yy) : (yy >= h - r ? yy - (h - 1 - r) : 0);
    int dy2 = dy * dy;
    bool y_bdr = (yy < 2 || yy >= h - 2);
    for (int xx = 0; xx < w; xx++) {
      int px = x + xx;
      if ((unsigned)px >= LCD_W)
        continue;
      int dx = (xx < r) ? (r - xx) : (xx >= w - r ? xx - (w - 1 - r) : 0);
      int d2 = dx * dx + dy2;
      if (dx > 0 && dy > 0 && d2 > r2)
        continue;
      bool is_bdr =
          y_bdr || xx < 2 || xx >= w - 2 || (dx > 0 && dy > 0 && d2 >= ri2);
      if (is_bdr && ba5 > 0)
        row[px] = b_sw;
      else if (fa5 > 0)
        row[px] = f_sw;
    }
  }
}

// 5×7 迷你英文+数字点阵（用于全息卡小标签与紧凑数值，支持 scale=1/2）
static void holo_mini_str(int ox, int oy, const char *s, int scale,
                          uint16_t col_le, float a) {
  static const struct {
    char c;
    uint8_t r[7];
  } FONT5X7[] = {
      {'0', {0x0E, 0x11, 0x13, 0x15, 0x19, 0x11, 0x0E}},
      {'1', {0x04, 0x0C, 0x04, 0x04, 0x04, 0x04, 0x0E}},
      {'2', {0x0E, 0x11, 0x01, 0x06, 0x08, 0x10, 0x1F}},
      {'3', {0x0E, 0x11, 0x01, 0x06, 0x01, 0x11, 0x0E}},
      {'4', {0x02, 0x06, 0x0A, 0x12, 0x1F, 0x02, 0x02}},
      {'5', {0x1F, 0x10, 0x1E, 0x01, 0x01, 0x11, 0x0E}},
      {'6', {0x06, 0x08, 0x10, 0x1E, 0x11, 0x11, 0x0E}},
      {'7', {0x1F, 0x01, 0x02, 0x04, 0x08, 0x08, 0x08}},
      {'8', {0x0E, 0x11, 0x11, 0x0E, 0x11, 0x11, 0x0E}},
      {'9', {0x0E, 0x11, 0x11, 0x0F, 0x01, 0x02, 0x0C}},
      {'A', {0x0E, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
      {'B', {0x1E, 0x11, 0x11, 0x1E, 0x11, 0x11, 0x1E}},
      {'C', {0x0E, 0x11, 0x10, 0x10, 0x10, 0x11, 0x0E}},
      {'D', {0x1C, 0x12, 0x11, 0x11, 0x11, 0x12, 0x1C}},
      {'E', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x1F}},
      {'F', {0x1F, 0x10, 0x10, 0x1E, 0x10, 0x10, 0x10}},
      {'G', {0x0E, 0x11, 0x10, 0x17, 0x11, 0x11, 0x0F}},
      {'H', {0x11, 0x11, 0x11, 0x1F, 0x11, 0x11, 0x11}},
      {'I', {0x0E, 0x04, 0x04, 0x04, 0x04, 0x04, 0x0E}},
      {'K', {0x11, 0x12, 0x14, 0x18, 0x14, 0x12, 0x11}},
      {'L', {0x10, 0x10, 0x10, 0x10, 0x10, 0x10, 0x1F}},
      {'M', {0x11, 0x1B, 0x15, 0x15, 0x11, 0x11, 0x11}},
      {'N', {0x11, 0x19, 0x15, 0x13, 0x11, 0x11, 0x11}},
      {'O', {0x0E, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
      {'P', {0x1E, 0x11, 0x11, 0x1E, 0x10, 0x10, 0x10}},
      {'R', {0x1E, 0x11, 0x11, 0x1E, 0x14, 0x12, 0x11}},
      {'S', {0x0F, 0x10, 0x10, 0x0E, 0x01, 0x01, 0x1E}},
      {'T', {0x1F, 0x04, 0x04, 0x04, 0x04, 0x04, 0x04}},
      {'U', {0x11, 0x11, 0x11, 0x11, 0x11, 0x11, 0x0E}},
      {'V', {0x11, 0x11, 0x11, 0x11, 0x11, 0x0A, 0x04}},
      {'W', {0x11, 0x11, 0x11, 0x15, 0x15, 0x1B, 0x11}},
      {'Y', {0x11, 0x11, 0x0A, 0x04, 0x04, 0x04, 0x04}},
      {'d', {0x01, 0x01, 0x0D, 0x13, 0x11, 0x13, 0x0D}},
      {'m', {0x00, 0x00, 0x1A, 0x15, 0x15, 0x11, 0x11}},
      {'v', {0x00, 0x00, 0x11, 0x11, 0x11, 0x0A, 0x04}},
      {'s', {0x00, 0x00, 0x0F, 0x10, 0x0E, 0x01, 0x1E}},
      {'k', {0x10, 0x10, 0x12, 0x14, 0x18, 0x14, 0x12}},
      {'-', {0x00, 0x00, 0x00, 0x1F, 0x00, 0x00, 0x00}},
      {'+', {0x00, 0x04, 0x04, 0x1F, 0x04, 0x04, 0x00}},
      {'.', {0x00, 0x00, 0x00, 0x00, 0x00, 0x0C, 0x0C}},
      {'/', {0x01, 0x01, 0x02, 0x04, 0x08, 0x10, 0x10}},
      {'%', {0x19, 0x19, 0x02, 0x04, 0x08, 0x13, 0x13}},
      {':', {0x00, 0x0C, 0x0C, 0x00, 0x0C, 0x0C, 0x00}},
      {'^', {0x04, 0x0E, 0x15, 0x04, 0x04, 0x04, 0x04}},
      {'_', {0x04, 0x04, 0x04, 0x04, 0x15, 0x0E, 0x04}}, // ^ = ↑, _ = ↓
  };
  const int ntab = (int)(sizeof(FONT5X7) / sizeof(FONT5X7[0]));
  while (*s) {
    char ch = *s++;
    if (ch != ' ') {
      for (int k = 0; k < ntab; k++) {
        if (FONT5X7[k].c == ch) {
          for (int gy = 0; gy < 7; gy++) {
            uint8_t row = FONT5X7[k].r[gy];
            for (int gx = 0; gx < 5; gx++) {
              if (!(row & (0x10 >> gx)))
                continue;
              for (int sy = 0; sy < scale; sy++)
                for (int sx = 0; sx < scale; sx++)
                  holo_px_blend(ox + gx * scale + sx, oy + gy * scale + sy,
                                col_le, a);
            }
          }
          break;
        }
      }
    }
    ox += 6 * scale;
  }
}

// 哆啦A梦纯圆球小圆手（3D 径向渐变 + 柔光晕 + 弹性挤压拉伸 + 点击涟漪）
static void holo_draw_round_hand(float cx, float cy, float sx, float sy,
                                 float alpha, float tap_pulse) {
  if (alpha <= 0.02f)
    return;
  const float r = 14.5f;
  const float rx = r * sx, ry = r * sy;
  const float arx = rx * 1.9f, ary = ry * 1.9f;
  const int x0 = (int)(cx - arx) - 2, x1 = (int)(cx + arx) + 2;
  const int y0 = (int)(cy - ary) - 2, y1 = (int)(cy + ary) + 2;

  // 1) 点击涟漪圆环
  if (tap_pulse > 0.03f) {
    float rr = r * (1.05f + (1.0f - tap_pulse) * 1.85f);
    float ra = tap_pulse * 0.85f * alpha;
    for (int i = 0; i < 72; i++) {
      float ang = (float)i * 0.087266f;
      int px = (int)lroundf(cx + cosf(ang) * rr);
      int py = (int)lroundf(cy + sinf(ang) * rr);
      holo_px_blend(px, py, 0x7E9F, ra);
      holo_px_blend(px + 1, py, 0x7E9F, ra * 0.7f);
    }
  }

  // 2) 圆球本体 + 柔青外光晕 + 左上高光点（全程无 sqrtf，纯二次距离近似）
  const float inv_rx = 1.0f / (rx > 1.0f ? rx : 1.0f);
  const float inv_ry = 1.0f / (ry > 1.0f ? ry : 1.0f);
  for (int py = y0; py <= y1; py++) {
    if ((unsigned)py >= LCD_H)
      continue;
    float ny = ((float)py - cy) * inv_ry;
    float ny2 = ny * ny;
    if (ny2 > 3.24f)
      continue;
    for (int px = x0; px <= x1; px++) {
      if ((unsigned)px >= LCD_W)
        continue;
      float nx = ((float)px - cx) * inv_rx;
      float d2 = nx * nx + ny2;
      if (d2 > 3.24f)
        continue;
      if (d2 <= 1.0f) {
        float edge_aa = (d2 > 0.78f) ? (1.0f - d2) * 4.54f : 1.0f;
        uint16_t body = blend565_i(0xFFFF, 0xAF1F, (int)(d2 * 32.0f));
        float hx = nx + 0.30f, hy = ny + 0.32f;
        if (hx * hx * 4.5f + hy * hy * 9.0f < 0.35f)
          body = 0xFFFF;
        holo_px_blend(px, py, body, alpha * edge_aa);
      } else {
        float g = 1.0f - (d2 - 1.0f) * 0.446f;
        if (g > 0.0f)
          holo_px_blend(px, py, 0x3DFF, g * g * 0.42f * alpha);
      }
    }
  }
}

// 展开的全息小窗口卡片（从被点中的光砖位置弹性弹出到模拟太正前方）
static void holo_draw_expanded_card(const holo_deck_t *h) {
  if (h->card_key < 0 || h->card_open <= 0.03f)
    return;
  float s = h->card_open;
  if (s < 0.08f)
    s = 0.08f;
  float alpha = h->card_open * 1.35f;
  if (alpha > 1.0f)
    alpha = 1.0f;
  float bob = sinf((float)h->t * 0.11f) * 2.5f *
              (h->card_open > 1.0f ? 1.0f : h->card_open);

  float prog = h->card_open > 1.06f ? 1.06f : h->card_open;
  float cx = h->card_from_x + ((float)CXC - h->card_from_x) * prog;
  float cy = h->card_from_y + (276.0f + bob - h->card_from_y) * prog;

  int cw = (int)lroundf(216.0f * s);
  int ch = (int)lroundf(96.0f * s);
  int x0 = (int)lroundf(cx) - cw / 2;
  int y0 = (int)lroundf(cy) - ch / 2;

  // 卡片底框（深青半透明玻璃 + 发光天青边框）
  holo_fill_rrect(x0, y0, cw, ch, 12, 0x08A4, 0.92f * alpha, 0x66BF,
                  0.90f * alpha);

  // 四角科幻角标（卡片展开过半后绘制清晰内容）
  if (h->card_open < 0.65f)
    return;
  float ca = (h->card_open - 0.65f) / 0.35f;
  if (ca > 1.0f)
    ca = 1.0f;
  const uint16_t c_hi = 0xB79F;
  const int bl = 9;
  holo_line(x0 + 4, y0 + 4, x0 + 4 + bl, y0 + 4, c_hi, 2, ca);
  holo_line(x0 + 4, y0 + 4, x0 + 4, y0 + 4 + bl, c_hi, 2, ca);
  holo_line(x0 + cw - 5 - bl, y0 + 4, x0 + cw - 5, y0 + 4, c_hi, 2, ca);
  holo_line(x0 + cw - 5, y0 + 4, x0 + cw - 5, y0 + 4 + bl, c_hi, 2, ca);
  holo_line(x0 + 4, y0 + ch - 5, x0 + 4 + bl, y0 + ch - 5, c_hi, 2, ca);
  holo_line(x0 + 4, y0 + ch - 5 - bl, x0 + 4, y0 + ch - 5, c_hi, 2, ca);
  holo_line(x0 + cw - 5 - bl, y0 + ch - 5, x0 + cw - 5, y0 + ch - 5, c_hi, 2,
            ca);
  holo_line(x0 + cw - 5, y0 + ch - 5 - bl, x0 + cw - 5, y0 + ch - 5, c_hi, 2,
            ca);

  // 顶部细标题栏
  static const char *const HDRS[4] = {"SIGNAL // RSRP", "THROUGHPUT // NET",
                                      "CELLULAR // 5G", "SYSTEM // STAT"};
  holo_fill_rrect(x0 + 8, y0 + 7, cw - 16, 17, 4, 0x1A6B, 0.55f * ca, 0, 0.0f);
  holo_mini_str(x0 + 14, y0 + 12, HDRS[h->card_key & 3], 1, 0x7E9F, ca);

  char line1[48], line2[48];
  if (h->card_key == 0) {
    // SIG：大号 RSRP + SINR + 5 格信号柱
    snprintf(line1, sizeof line1, "%d dBm", g_stat.rsrp);
    snprintf(line2, sizeof line2, "SINR %d dB", g_stat.sinr);
    holo_mini_str(x0 + 14, y0 + 36, line1, 2, 0xFFFF, ca);
    holo_mini_str(x0 + 14, y0 + 66, line2, 1, 0x8D37, ca);
    int bars =
        g_stat.rsrp >= -85
            ? 5
            : (g_stat.rsrp >= -95
                   ? 4
                   : (g_stat.rsrp >= -105 ? 3 : (g_stat.rsrp >= -115 ? 2 : 1)));
    for (int i = 0; i < 5; i++) {
      int bh = 8 + i * 6;
      uint16_t bc = (i < bars) ? (bars >= 3 ? 0x262B : 0xF4E1) : 0x2968;
      holo_fill_rrect(x0 + cw - 62 + i * 10, y0 + 76 - bh, 7, bh, 2, bc, ca, 0,
                      0.0f);
    }
  } else if (h->card_key == 1) {
    // NET：实时 DL/UL + 真实吞吐历史折线图（非正弦波！）
    if (g_stat.dl >= 100000)
      snprintf(line1, sizeof line1, "_%.1fM", g_stat.dl / 1e6);
    else
      snprintf(line1, sizeof line1, "_%ldk", g_stat.dl / 1000);
    if (g_stat.ul >= 100000)
      snprintf(line2, sizeof line2, "^%.1fM/s", g_stat.ul / 1e6);
    else
      snprintf(line2, sizeof line2, "^%ldk/s", g_stat.ul / 1000);
    holo_mini_str(x0 + 12, y0 + 36, line1, 2, 0x4EF0, ca);
    holo_mini_str(x0 + 12, y0 + 66, line2, 1, 0xFDE4, ca);

    // 右侧真实历史吞吐迷你图框 (94×48)
    int gx = x0 + cw - 104, gy = y0 + 32, gw = 94, gh = 48;
    holo_fill_rrect(gx, gy, gw, gh, 5, 0x0CE6, 0.85f * ca, 0x1A6B, 0.50f * ca);
    holo_line(gx + 3, gy + gh / 2, gx + gw - 4, gy + gh / 2, 0x1A6B, 1,
              0.45f * ca);

    int cnt = g_thr_cnt < 20 ? g_thr_cnt : 20;
    if (cnt >= 2) {
      int32_t maxv = 200;
      for (int i = 0; i < cnt; i++) {
        int idx = (g_thr_head - cnt + i + 2 * THR_HIST_N) % THR_HIST_N;
        if (g_dl_hist[idx] > maxv)
          maxv = g_dl_hist[idx];
        if (g_ul_hist[idx] > maxv)
          maxv = g_ul_hist[idx];
      }
      maxv = maxv + maxv / 5;
      int prev_x = -1, prev_yd = -1, prev_yu = -1;
      for (int i = 0; i < cnt; i++) {
        int idx = (g_thr_head - cnt + i + 2 * THR_HIST_N) % THR_HIST_N;
        int px = gx + 4 + i * (gw - 8) / (cnt - 1);
        int yd = gy + gh - 4 - (int)((long)g_dl_hist[idx] * (gh - 10) / maxv);
        int yu = gy + gh - 4 - (int)((long)g_ul_hist[idx] * (gh - 10) / maxv);
        if (yd < gy + 4)
          yd = gy + 4;
        if (yu < gy + 4)
          yu = gy + 4;
        if (prev_x >= 0) {
          // 下行淡绿面积填充 + 折线
          for (int fx = prev_x; fx <= px; fx++) {
            int fy = prev_yd + (yd - prev_yd) * (fx - prev_x) /
                                   (px > prev_x ? (px - prev_x) : 1);
            for (int yv = fy + 1; yv < gy + gh - 3; yv++)
              holo_px_blend(fx, yv, 0x262B, 0.20f * ca);
          }
          holo_line(prev_x, prev_yd, px, yd, 0x4EF0, 2, ca);
          holo_line(prev_x, prev_yu, px, yu, 0xFDE4, 1, ca);
        }
        prev_x = px;
        prev_yd = yd;
        prev_yu = yu;
      }
    }
  } else if (h->card_key == 2) {
    // 5G：运营商 + 主/辅频段 + 载波数 + PCI 小区号
    const char *isp = mood_isp_name();
    if (g_stat.band1[0])
      snprintf(line1, sizeof line1, "%s B%s+%s", isp,
               g_stat.band[0] ? g_stat.band : "-", g_stat.band1);
    else
      snprintf(line1, sizeof line1, "%s B%s", isp,
               g_stat.band[0] ? g_stat.band : "-");
    if (g_stat.pci[0])
      snprintf(line2, sizeof line2, "%s %dCC PCI %s",
               g_stat.mode[0] ? g_stat.mode : "5G", g_stat.band_count,
               g_stat.pci);
    else
      snprintf(line2, sizeof line2, "%s %dCC CARRIER",
               g_stat.mode[0] ? g_stat.mode : "5G", g_stat.band_count);
    holo_mini_str(x0 + 12, y0 + 36, line1, 2, 0xFFFF, ca);
    holo_mini_str(x0 + 12, y0 + 66, line2, 1, 0x3DFF, ca);
  } else {
    // SYS：温度 + 电量 + 迷你电池条
    snprintf(line1, sizeof line1, "%dC  %d%%", g_stat.temp, g_batt);
    snprintf(line2, sizeof line2, "FW " FW_VER_FMT, FW_VER_ARGS);
    holo_mini_str(x0 + 14, y0 + 36, line1, 2, 0xFFFF, ca);
    holo_mini_str(x0 + 14, y0 + 66, line2, 1, 0x8D37, ca);
    int bx = x0 + cw - 54, by = y0 + 54;
    holo_fill_rrect(bx, by, 38, 18, 4, 0x10C4, ca, 0x8D17, ca);
    int fw = 30 * (g_batt > 100 ? 100 : (g_batt < 0 ? 0 : g_batt)) / 100;
    if (fw > 2)
      holo_fill_rrect(bx + 4, by + 4, fw, 10, 2, g_batt > 40 ? 0x262B : 0xF4E1,
                      ca, 0, 0.0f);
  }
}

// 科幻 AMOLED 开机动画（el = 0..2.1s；阶段 2 仅清/推有效脏带 y=116..396，省 40%
// 带宽）
void display_boot_frame(float el) {
  static bool s_boot_outer_cleared = false;
  if (el < 0.08f)
    s_boot_outer_cleared = false;
  bool full_band = (el < 0.72f) || !s_boot_outer_cleared;
  const int BY0 = full_band ? 0 : 116;
  const int BY1 = full_band ? LCD_H : 396;
  if (el >= 0.72f)
    s_boot_outer_cleared = true;
  memset(g_holo + (size_t)BY0 * LCD_W, 0x00, (size_t)(BY1 - BY0) * LCD_W * 2);

  // 阶段 1 (0.00 - 0.70s)：中央光点引燃 → 青色雷达波纹一圈荡开
  if (el < 0.70f) {
    float u = el / 0.58f;
    if (u > 1.0f)
      u = 1.0f;
    float ease = 1.0f - (1.0f - u) * (1.0f - u) * (1.0f - u);
    float r = 6.0f + ease * 212.0f;
    float alpha =
        (el < 0.45f) ? (0.95f - u * 0.35f) : (1.0f - (el - 0.45f) / 0.25f);
    if (alpha < 0.0f)
      alpha = 0.0f;
    int steps = 180;
    for (int i = 0; i < steps; i++) {
      float a = (float)i * (6.2831853f / (float)steps);
      int px = CXC + (int)lroundf(cosf(a) * r);
      int py = CXC + (int)lroundf(sinf(a) * r);
      holo_px_blend(px, py, 0x3DFF, alpha);
      holo_px_blend(px + 1, py, 0x3DFF, alpha * 0.75f);
      holo_px_blend(px, py + 1, 0x3DFF, alpha * 0.75f);
    }
    if (u < 0.40f) {
      float da = 1.0f - u / 0.40f;
      int dr = (int)(10.0f * da) + 2;
      for (int dy = -dr; dy <= dr; dy++)
        for (int dx = -dr; dx <= dr; dx++)
          if (dx * dx + dy * dy <= dr * dr)
            holo_px_blend(CXC + dx, CXC + dy, 0xE7FF, da);
    }
  }

  // 阶段 2 (0.38 - 2.10s)：眼睛从细缝缓缓睁开 + 醒来眨眼 + 腮红柔和淡入 +
  // MONITA v1.xx
  if (el >= 0.38f) {
    float u = (el - 0.38f) / 0.52f;
    if (u > 1.0f)
      u = 1.0f;
    float ease = 1.0f - (1.0f - u) * (1.0f - u) * (1.0f - u);
    float openK = 0.04f + ease * 0.96f;
    if (el > 1.15f && el < 1.48f) {
      float bu = (el - 1.15f) / 0.33f;
      openK = 1.0f - sinf(bu * 3.1415926f) * 0.92f;
    }
    float gx = 0.0f;
    if (el > 1.50f && el < 2.05f) {
      float gu = (el - 1.50f) / 0.55f;
      gx = sinf(gu * 3.1415926f) * 11.0f;
    }
    float ba = 0.0f;
    if (el > 1.35f) {
      float bu = (el - 1.35f) / 0.65f;
      if (bu > 1.0f)
        bu = 1.0f;
      ba = bu * bu * (3.0f - 2.0f * bu);
    }
    s_blush_amt = ba;
    mood_t bm = MOODS[M_HAPPY];
    bm.glow = 10.0f + ease * 16.0f;
    draw_face_frame(&bm, 0, 0.0f, gx, openK, false);
    for (int ry = 0; ry < RH; ry++)
      memcpy(g_holo + (size_t)(RY0 + ry) * LCD_W + RX0,
             g_face + (size_t)ry * RW, (size_t)RW * 2);

    float ta = 0.0f;
    if (el > 0.50f && el < 1.85f) {
      if (el < 0.80f)
        ta = (el - 0.50f) / 0.30f;
      else if (el > 1.45f)
        ta = (1.85f - el) / 0.40f;
      else
        ta = 1.0f;
    }
    if (ta > 0.02f) {
      char ver[24];
      int len = snprintf(ver, sizeof ver, "MONITA  " FW_VER_FMT, FW_VER_ARGS);
      holo_mini_str(CXC - (len * 12) / 2, 368, ver, 2, 0x963D, ta * 0.85f);
    }
  }

  blit_psram(g_holo + (size_t)BY0 * LCD_W, 0, BY0, LCD_W, BY1 - BY0);
}

// 正面 2.5D 弧形全息台 + 弹性展开小窗口 + 哆啦A梦圆手（支持 360°
// 指南针定点旋转直推）
void display_holo_deck(const holo_deck_t *h) {
  const int64_t t0 = esp_timer_get_time();
  const bool rotated = (fabsf(h->roll) >= 0.018f);
  const int HY0 = 116, HY1 = 412, HROWS = HY1 - HY0;
  if (rotated) {
    memset(g_holo, 0x00, (size_t)LCD_W * LCD_H * 2);
  } else {
    memset(g_holo + (size_t)HY0 * LCD_W, 0x00, (size_t)HROWS * LCD_W * 2);
  }

  // 1) 底层脸缓冲 (g_face)
  for (int ry = 0; ry < RH; ry++)
    memcpy(g_holo + (size_t)(RY0 + ry) * LCD_W + RX0, g_face + (size_t)ry * RW,
           (size_t)RW * 2);

  // 2) 正面 2.5D 弧形全息控制台（下缘弧线 y = 352 + (1 - u²)*28）
  const float open =
      h->open_amt > 1.0f ? 1.0f : (h->open_amt < 0.0f ? 0.0f : h->open_amt);
  const float deck_y = 352.0f, deck_rx = 156.0f * open, curve_drop = 28.0f;
  const float deck_dim =
      1.0f - (h->card_open > 1.0f ? 0.45f : h->card_open * 0.45f);

  if (open > 0.03f) {
    // 上下两条透视发光轨道
    for (int rail = 0; rail < 2; rail++) {
      float yoff = rail == 0 ? -22.0f : 22.0f;
      float ra = (rail == 0 ? 0.58f : 0.80f) * open * deck_dim;
      int px0 = -1, py0 = -1;
      for (int i = 0; i <= 24; i++) {
        float u = -1.0f + 2.0f * (float)i / 24.0f;
        int px = CXC + (int)lroundf(u * deck_rx);
        int py = (int)lroundf(deck_y + (1.0f - u * u) * curve_drop + yoff);
        if (px0 >= 0)
          holo_line(px0, py0, px, py, 0x3DFF, rail == 0 ? 1 : 2, ra);
        px0 = px;
        py0 = py;
      }
    }

    // 4 块弧形光砖（SIG / NET / 5G / SYS），预计算颜色顺序直写 PSRAM
    static const float U0[4] = {-0.92f, -0.44f, 0.03f, 0.50f};
    static const float U1[4] = {-0.50f, -0.03f, 0.44f, 0.92f};
    static const char *const TAGS[4] = {"SIG", "NET", "5G", "SYS"};
    for (int k = 0; k < 4; k++) {
      float g = h->tile_glow[k];
      if (g < 0.0f)
        g = 0.0f;
      else if (g > 1.0f)
        g = 1.0f;
      float lift = -5.0f * g;
      float dim = (g > 0.3f) ? 1.0f : deck_dim;
      uint16_t fill_sw =
          scale565_sw(0x3DFF, (int)((0.18f + 0.28f * g) * open * dim * 32.0f));
      uint16_t bdr_sw =
          scale565_sw(blend565_i(0x3DFF, 0xC7BF, (int)(g * 32.0f)),
                      (int)((0.45f + 0.52f * g) * open * dim * 32.0f));

      int x_start = CXC + (int)lroundf(U0[k] * deck_rx);
      int x_end = CXC + (int)lroundf(U1[k] * deck_rx);
      if (x_end <= x_start + 2)
        continue;
      float inv_rx = 1.0f / (deck_rx > 1.0f ? deck_rx : 1.0f);
      for (int x = x_start; x <= x_end; x++) {
        float u = (float)(x - CXC) * inv_rx;
        float yc = deck_y + (1.0f - u * u) * curve_drop + lift;
        int yt = (int)lroundf(yc - 17.0f), yb = (int)lroundf(yc + 17.0f);
        bool side = (x <= x_start + 1 || x >= x_end - 1);
        for (int y = yt; y <= yb; y++) {
          if ((unsigned)y >= LCD_H)
            continue;
          g_holo[(size_t)y * LCD_W + x] =
              (side || y <= yt + 1 || y >= yb - 1) ? bdr_sw : fill_sw;
        }
      }
      if (open > 0.55f) {
        float uc = (U0[k] + U1[k]) * 0.5f;
        int tx = CXC + (int)lroundf(uc * deck_rx) - (int)strlen(TAGS[k]) * 3;
        int ty =
            (int)lroundf(deck_y + (1.0f - uc * uc) * curve_drop + lift) - 3;
        holo_mini_str(tx, ty, TAGS[k], 1,
                      blend565_i(0x96BD, 0xFFFF, (int)(g * 32.0f)),
                      0.90f * dim);
      }
    }
  }

  // 3) 弹性展开的全息页面小窗口
  holo_draw_expanded_card(h);

  // 4) 挥手发光拖尾光带
  for (int i = 1; i < h->trail_n; i++) {
    float frac = (float)i / (float)h->trail_n;
    holo_line((int)lroundf(h->trail_x[i - 1]), (int)lroundf(h->trail_y[i - 1]),
              (int)lroundf(h->trail_x[i]), (int)lroundf(h->trail_y[i]), 0x7E9F,
              (int)(2 + frac * 5), frac * 0.72f);
  }

  // 5) 哆啦A梦纯圆球小圆手
  holo_draw_round_hand(h->hand_x, h->hand_y, h->hand_sx, h->hand_sy,
                       h->hand_alpha, h->tap_pulse);

  const int64_t t1 = esp_timer_get_time();
  if (!rotated) {
    if (s_was_rotated) {
      // 从旋转态回到正立全息态时清掉上下外缘残留
      s_was_rotated = false;
      memset(g_chunk[0], 0x00, (size_t)LCD_W * FACE_CHUNK * 2);
      for (int y = 0; y < HY0; y += FACE_CHUNK) {
        int rows = (y + FACE_CHUNK <= HY0) ? FACE_CHUNK : (HY0 - y);
        safe_blit(0, y, LCD_W, y + rows, g_chunk[0]);
      }
      for (int y = HY1; y < LCD_H; y += FACE_CHUNK) {
        int rows = (y + FACE_CHUNK <= LCD_H) ? FACE_CHUNK : (LCD_H - y);
        safe_blit(0, y, LCD_W, y + rows, g_chunk[0]);
      }
    }
    blit_psram(g_holo + (size_t)HY0 * LCD_W, 0, HY0, LCD_W, HROWS);
  } else {
    // 16.16 定点流式旋转进乒乓内部 DMA 缓冲，边旋边推（CPU 旋转与 80MHz QSPI
    // DMA 并行！）
    const int32_t ca_fp = (int32_t)lroundf(cosf(h->roll) * 65536.0f);
    const int32_t sa_fp = (int32_t)lroundf(sinf(h->roll) * 65536.0f);
    const int32_t c_fp = (int32_t)CXC << 16;
    int cur = 0;
    bool inflight = false;
    for (int y0 = 0; y0 < LCD_H; y0 += FACE_CHUNK) {
      int rows = (y0 + FACE_CHUNK <= LCD_H) ? FACE_CHUNK : (LCD_H - y0);
      uint16_t *buf = g_chunk[cur];
      for (int r = 0; r < rows; r++) {
        int dy = (y0 + r) - CXC;
        int32_t sx_fp = c_fp - CXC * ca_fp - dy * sa_fp;
        int32_t sy_fp = c_fp - CXC * sa_fp + dy * ca_fp;
        uint16_t *dst = buf + (size_t)r * LCD_W;
        for (int x = 0; x < LCD_W; x++) {
          int ix = sx_fp >> 16, iy = sy_fp >> 16;
          dst[x] = ((unsigned)ix < LCD_W && (unsigned)iy < LCD_H)
                       ? g_holo[(size_t)iy * LCD_W + ix]
                       : 0;
          sx_fp += ca_fp;
          sy_fp += sa_fp;
        }
      }
      if (inflight) {
        xSemaphoreTake(s_blit_done, portMAX_DELAY);
        inflight = false;
      }
      for (int k = 0; k < 6; k++) {
        if (esp_lcd_panel_draw_bitmap(s_panel, 0, y0, LCD_W, y0 + rows, buf) ==
            ESP_OK) {
          inflight = true;
          break;
        }
        vTaskDelay(pdMS_TO_TICKS(4));
      }
      cur ^= 1;
    }
    if (inflight)
      xSemaphoreTake(s_blit_done, portMAX_DELAY);
    s_was_rotated = true;
  }
  const int64_t t2 = esp_timer_get_time();

  static int hn = 0;
  if ((hn++ % 15) == 0) {
    int fms = (int)(g_render_us / 1000);
    int dms = (int)((t1 - t0) / 1000);
    int bms = (int)((t2 - t1) / 1000);
    int tot = fms + dms + bms;
    ESP_LOGI(TAG, "BENCH holo: total=%dms (face=%d draw=%d blit=%d) ~%dfps",
             tot, fms, dms, bms, tot > 0 ? (1000 / tot) : 99);
  }
}
